/*

Robot arm controller for the ESP32 (Wemos D1 Mini ESP32) + PCA9685.

The ESP32 creates its own WiFi network. Connect a phone to it and open
http://arm.local (or http://192.168.4.1) to move the arm with buttons.

Serial (115200, newline) still works for testing:
  "yaw height distance tipYaw tipPitch tipRoll"  moves the tip there
  "j <joint 0-5> <servo degrees>"                 moves one servo, skipping the IK

*/

#include <Wire.h>
#include <Adafruit_PWMServoDriver.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>

// ============================================
//    SETTINGS
// ============================================

// WiFi network created by the arm. The password needs at least 8 characters.
#define AP_SSID     "reXera-arm"
#define AP_PASSWORD "rexera1234"
#define HOSTNAME    "arm" // Page at http://arm.local

// Depending on your servo make/model, these values may need tweaking
// to reach the full 0-180 degree sweep
#define SERVOMIN  150 // This is the 'minimum' pulse length count (out of 4096)
#define SERVOMAX  600 // This is the 'maximum' pulse length count (out of 4096)

#define SERVOCUANTITY 6 // number of servos used

// Arm dimensions (mm)
#define WAIST_HEIGHT 80              // Base to shoulder axis, vertical
#define WAIST_FRONT_DISPLACEMENT 44  // Waist (yaw) axis to shoulder axis, forward
#define ARM_LENGTH 117               // Shoulder axis to elbow axis
#define SHOULDER_UP_DISPLACEMENT 20  // Elbow axis to forearm roll axis, perpendicular to the forearm
#define SHOULDER_LENGTH 118          // Elbow axis to wrist pitch axis, along the forearm
#define WRIST_LENGTH 90              // Wrist pitch axis to tip

// Movement
#define MOTION_INTERVAL_MS 20    // Time between servo updates
#define SERVO_SPEED        60.0f // Speed of the joint that moves furthest (degrees/s)

// Low amp mode: move one group of joints at a time, to limit the current draw.
// Shoulder and elbow share a group, so the forearm doesn't swing while one waits.
bool lowAmpMode = true;

// Serial commands
#define SERIAL_LINE_LENGTH 80

// ============================================
//    JOINTS
// ============================================

enum Joint : uint8_t {
  WAIST,
  SHOULDER,
  ELBOW,
  FOREARM,
  WRIST_PITCH,
  WRIST_ROLL
};

// PCA9685 output channel of each joint, indexed by Joint
const uint8_t SERVO_CHANNELS[SERVOCUANTITY] = { 0, 1, 2, 3, 4, 5 };

// Low amp mode group of each joint, indexed by Joint. Lower groups move first.
const uint8_t JOINT_GROUP[SERVOCUANTITY] = { 1, 0, 0, 1, 2, 2 };

// Servo limits (degrees), and for the joints with a linear mapping:
// servo = zero + dir * IK angle. Shoulder and elbow use the tables below instead.
struct JointConfig {
  int minDeg;
  int maxDeg;
  int zero; // Servo degree when the IK angle is 0
  int dir;  // 1 or -1
};

// Indexed by Joint. Measured on the real arm with the "j" command (2026-12-02).
// IK angles: yaw is positive to the left (seen from above), pitch is positive up,
// roll is positive counterclockwise seen from the tip. The wrist angles are 0 when
// the wrist is in line with the forearm and not rolled.
const JointConfig JOINTS[SERVOCUANTITY] = {
  {  0, 180,   0,  1 }, // WAIST: 0 = forward, 90 = ~95 deg left
  { 20,  80,   0,  0 }, // SHOULDER: SHOULDER_TABLE. 90 and above hits the mechanics
  { 55, 140,   0,  0 }, // ELBOW: ELBOW_TABLE. 40 hits the mechanics
  {  0, 180, 120,  1 }, // FOREARM: 120 = not rolled, lower = clockwise seen from the tip
  {  0, 180,  90, -1 }, // WRIST_PITCH: 90 = straight, 0 = up
  {  0, 180, 120,  1 }  // WRIST_ROLL: 90 = ~30 deg clockwise. TODO: direction assumed same as FOREARM
};

// Measured servo degree -> joint angle pairs. Between points the code interpolates.
// The angle must increase down the table; the servo must go the same way all along
// (all increasing or all decreasing). The ends of each table are the joint's limits.
struct AnglePoint {
  int servo;
  int angle; // Degrees from the horizontal, positive up
};

// Upper arm pitch (90 = vertical, more = leaning back), measured with the phone (2026-12-02).
// Increasing the servo leans the arm forward.
const AnglePoint SHOULDER_TABLE[] = {
  { 80,  54 },
  { 65,  69 },
  { 50,  88 },
  { 35, 111 },
  { 20, 125 }
};
const uint8_t SHOULDER_TABLE_SIZE = sizeof(SHOULDER_TABLE) / sizeof(SHOULDER_TABLE[0]);

// The elbow servo is at the base and moves the forearm through a linkage, so the forearm
// angle isn't proportional to the servo degree. ELBOW_TABLE maps them (forearm pitch),
// measured with the shoulder servo at ELBOW_TABLE_SHOULDER_SERVO.
#define ELBOW_TABLE_SHOULDER_SERVO 50
const AnglePoint ELBOW_TABLE[] = {
  {  55, -71 },
  {  70, -60 },
  {  80, -49 },
  {  90, -34 },
  { 100, -22 },
  { 110, -14 },
  { 125,   9 },
  { 140,  30 }
};
const uint8_t ELBOW_TABLE_SIZE = sizeof(ELBOW_TABLE) / sizeof(ELBOW_TABLE[0]);

// How much the forearm turns when the upper arm turns, with the elbow servo still:
// 1 = turns with the upper arm, 0 = keeps its angle (parallelogram linkage),
// negative = turns the other way. Fitted from the forearm at shoulder 30 and 80
// (-0.18 and -0.33 there), so expect a few degrees of error far from shoulder 50.
#define ELBOW_SHOULDER_COUPLING -0.27f

// Servo degrees used at startup if HOME_POSE can't be reached
const int DEFAULT_SERVOS[SERVOCUANTITY] = { 90, 50, 105, 120, 90, 120 };

// ============================================
//    POSES
// ============================================

// Tip position and orientation: v[YAW], v[HEIGHT], ...
//   yaw:      direction of the tip around the waist axis (degrees, left positive)
//   height:   height of the tip above the base (mm)
//   distance: horizontal distance from the waist axis to the tip (mm)
//   tipYaw, tipPitch, tipRoll: tip orientation (degrees), applied in that order.
//     At 0, 0, 0 the tip points horizontally outwards, along the given yaw.
enum PoseAxis : uint8_t { YAW, HEIGHT, DISTANCE, TIP_YAW, TIP_PITCH, TIP_ROLL, POSE_AXES };
struct ArmPose {
  float v[POSE_AXES];
};

const ArmPose HOME_POSE = {{ 90, 180, 200, 0, 0, 0 }};

// The web controls keep the pose in this box. The IK also refuses what the arm can't reach.
const float POSE_MIN[POSE_AXES] = {   0, 100, 120, -60, -80, -90 };
const float POSE_MAX[POSE_AXES] = { 180, 260, 260,  60,  60,  90 };
#define MAX_NUDGE 30 // Largest step one web request may make (mm or degrees)

// ============================================
//    STATE
// ============================================

// Data flow:
//   web page / serial -> moveArmTo() -> runIK() -> target
//   target -> updateMotion() -> servoPos -> writeServos()
ArmPose currentPose = HOME_POSE;  // Last pose sent to the arm
int target[SERVOCUANTITY];        // Servo degrees the arm is moving to
float servoPos[SERVOCUANTITY];    // Where each servo is right now (degrees)
unsigned long lastMotionMs = 0;

char serialLine[SERIAL_LINE_LENGTH];
uint8_t serialLength = 0;
bool serialOverflow = false;

// Called this way to use the default address 0x40
Adafruit_PWMServoDriver pwm = Adafruit_PWMServoDriver();
WebServer server(80);
DNSServer dnsServer;

// ============================================
//    SETUP AND LOOP
// ============================================

void setup() {
  Serial.begin(115200);

  // Initialize I2C pins explicitly for ESP32 D1 Mini (SDA = 21, SCL = 22)
  Wire.begin(21, 22);
  pwm.begin();
  pwm.setPWMFreq(60);  // Analog servos run at ~60 Hz updates

  // The servos' start position is unknown, so go straight to the home pose
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) target[joint] = DEFAULT_SERVOS[joint];
  if (!moveArmTo(HOME_POSE)) Serial.println("ERR home pose out of reach, using DEFAULT_SERVOS");
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) servoPos[joint] = target[joint];
  writeServos();

  setupWeb();
  Serial.println("Ready. Join WiFi \"" AP_SSID "\" and open http://" HOSTNAME ".local");
}

void loop() {
  dnsServer.processNextRequest();
  server.handleClient();
  readSerialCommand();

  if (millis() - lastMotionMs >= MOTION_INTERVAL_MS) {
    lastMotionMs = millis();
    updateMotion();
    writeServos();
  }
}

// ============================================
//    WEB PAGE
// ============================================

const char PAGE[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no">
<title>Arm</title>
<style>
body{font-family:sans-serif;background:#111;color:#eee;margin:0;padding:12px;text-align:center;
  user-select:none;-webkit-user-select:none;-webkit-touch-callout:none}
h2{margin:16px 0 6px;font-size:15px;color:#999;font-weight:normal}
.g{display:grid;grid-template-columns:1fr 1fr;gap:8px;max-width:420px;margin:auto}
button{font-size:18px;padding:18px 4px;border:0;border-radius:10px;background:#2b2b2b;color:#eee;touch-action:none}
button:active{background:#2a7}
#st{font-family:monospace;font-size:13px;color:#8c8;min-height:2.8em;max-width:420px;margin:4px auto}
#st.err{color:#e66}
</style></head><body>
<div id="st">Connecting...</div>
<h2>Arm</h2>
<div class="g">
<button data-k="0" data-s="1">&#9664; Hip left</button><button data-k="0" data-s="-1">Hip right &#9654;</button>
<button data-k="1" data-s="1">&#9650; Up</button><button data-k="1" data-s="-1">&#9660; Down</button>
<button data-k="2" data-s="1">Front</button><button data-k="2" data-s="-1">Back</button>
</div>
<h2>Tip</h2>
<div class="g">
<button data-k="4" data-s="1">Tilt up</button><button data-k="4" data-s="-1">Tilt down</button>
<button data-k="3" data-s="1">Turn left</button><button data-k="3" data-s="-1">Turn right</button>
<button data-k="5" data-s="1">Roll &#8634;</button><button data-k="5" data-s="-1">Roll &#8635;</button>
</div>
<h2>&nbsp;</h2>
<div class="g"><button id="fine">Step: normal</button><button id="home">Home</button></div>
<script>
const st=document.getElementById('st');
const names=['hip','height','dist','tipYaw','tipPitch','tipRoll'];
let busy=false,timer=null,fine=false;
function show(j){
  st.className=j.ok?'':'err';
  st.textContent=(j.ok?'':'Limit reached. ')+j.pose.map((v,i)=>names[i]+' '+v).join('  ');
}
function req(url){
  if(busy)return; // Skip while the last request is still going, so they don't pile up
  busy=true;
  fetch(url).then(r=>r.json()).then(show)
    .catch(()=>{st.className='err';st.textContent='No connection to the arm';})
    .finally(()=>busy=false);
}
function nudge(b){
  const k=+b.dataset.k, mm=(k==1||k==2);
  const step=mm?(fine?2:8):(fine?1:5);
  req('/nudge?k='+k+'&v='+step*b.dataset.s);
}
function stop(){clearInterval(timer);timer=null;}
document.querySelectorAll('[data-k]').forEach(b=>{
  b.addEventListener('pointerdown',e=>{e.preventDefault();stop();nudge(b);timer=setInterval(()=>nudge(b),120);});
  ['pointerup','pointerleave','pointercancel'].forEach(ev=>b.addEventListener(ev,stop));
});
document.getElementById('home').onclick=()=>req('/home');
document.getElementById('fine').onclick=e=>{fine=!fine;e.target.textContent='Step: '+(fine?'fine':'normal');};
document.oncontextmenu=e=>e.preventDefault();
req('/pose');
</script>
</body></html>)rawliteral";

/* Starts the WiFi network, the DNS (every name points to the arm), mDNS and the web server */
void setupWeb() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  dnsServer.start(53, "*", WiFi.softAPIP());
  MDNS.begin(HOSTNAME);
  MDNS.addService("http", "tcp", 80);

  server.on("/", []() { server.send(200, "text/html", PAGE); });
  server.on("/pose", []() { sendPose(true); });
  server.on("/home", []() { sendPose(moveArmTo(HOME_POSE)); });
  server.on("/nudge", handleNudge);
  // Anything else (like the phone's "is there internet?" check) gets the page,
  // so most phones open it by themselves after joining the network
  server.onNotFound([]() {
    server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
}

/* /nudge?k=<PoseAxis>&v=<step>: moves the pose by step along one axis, if the arm can get there */
void handleNudge() {
  int axis = server.arg("k").toInt();
  float step = server.arg("v").toFloat();
  if (!server.hasArg("k") || axis < 0 || axis >= POSE_AXES || !(fabsf(step) <= MAX_NUDGE)) {
    server.send(400, "text/plain", "expected /nudge?k=0-5&v=step");
    return;
  }

  ArmPose next = currentPose;
  next.v[axis] = constrain(next.v[axis] + step, POSE_MIN[axis], POSE_MAX[axis]);
  bool ok = next.v[axis] != currentPose.v[axis] && moveArmTo(next);
  sendPose(ok);
}

/* Replies with {"ok":true/false,"pose":[...]}, the pose being currentPose */
void sendPose(bool ok) {
  char json[128];
  const float* v = currentPose.v;
  snprintf(json, sizeof(json), "{\"ok\":%s,\"pose\":[%.0f,%.0f,%.0f,%.0f,%.0f,%.0f]}",
           ok ? "true" : "false", v[0], v[1], v[2], v[3], v[4], v[5]);
  server.send(200, "application/json", json);
}

// ============================================
//    SERIAL COMMANDS
// ============================================

/* Reads lines from serial: a pose ("yaw height distance tipYaw tipPitch tipRoll",
   separated by spaces or commas), or "j <joint> <servo degrees>" */
void readSerialCommand() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;

    if (c != '\n') {
      if (serialLength < SERIAL_LINE_LENGTH - 1) {
        serialLine[serialLength++] = c;
      } else {
        serialOverflow = true;
      }
      continue;
    }

    // A full line
    serialLine[serialLength] = '\0';
    bool overflow = serialOverflow;
    serialLength = 0;
    serialOverflow = false;

    if (overflow) {
      Serial.println("ERR line too long");
    } else if (serialLine[0] == 'j') {
      runJointCommand(serialLine + 1);
    } else if (serialLine[0] != '\0') {
      ArmPose pose;
      if (!parsePose(serialLine, pose)) {
        Serial.println("ERR expected: yaw height distance tipYaw tipPitch tipRoll");
      } else {
        Serial.println(moveArmTo(pose) ? "OK" : "ERR pose out of reach");
      }
    }
  }
}

/* Calibration command "j <joint> <servo degrees>": moves one servo, skipping the IK.
   joint: 0 waist, 1 shoulder, 2 elbow, 3 forearm, 4 wrist pitch, 5 wrist roll.
   The web controls don't know about it: their next step moves from currentPose again. */
void runJointCommand(const char* text) {
  char* end;
  long joint = strtol(text, &end, 10);
  bool valid = end != text && joint >= 0 && joint < SERVOCUANTITY;
  text = end;
  long degree = strtol(text, &end, 10);
  if (!valid || end == text) {
    Serial.println("ERR expected: j <joint 0-5> <servo degrees>");
    return;
  }

  target[joint] = constrain(degree, JOINTS[joint].minDeg, JOINTS[joint].maxDeg);
  Serial.print("OK joint ");
  Serial.print(joint);
  Serial.print(" -> ");
  Serial.println(target[joint]);
}

/* Reads 6 numbers from text into pose. Returns false if text isn't exactly 6 numbers. */
bool parsePose(const char* text, ArmPose& pose) {
  for (uint8_t i = 0; i < POSE_AXES; i++) {
    char* end;
    pose.v[i] = strtof(text, &end);
    if (end == text) return false;
    text = end;
    while (*text == ' ' || *text == '\t' || *text == ',') text++;
  }
  return *text == '\0';
}

// ============================================
//    POSE -> target (IK)
// ============================================

/* Calculates the servo degrees that place the tip at the pose.
   Returns false if the pose can't be reached within the joint limits. */
bool runIK(const ArmPose& pose, int servos[SERVOCUANTITY]) {
  float ty = pose.v[TIP_YAW] * DEG_TO_RAD;
  float tp = pose.v[TIP_PITCH] * DEG_TO_RAD;
  float tr = pose.v[TIP_ROLL] * DEG_TO_RAD;

  // 1. Step back from the tip to the wrist center.
  //    If the tip points sideways, the waist must turn to face the wrist, not the tip.
  float wristX = pose.v[DISTANCE] - WRIST_LENGTH * cosf(tp) * cosf(ty);
  float wristY = -WRIST_LENGTH * cosf(tp) * sinf(ty);
  float wristZ = pose.v[HEIGHT] - WRIST_LENGTH * sinf(tp);
  if (wristX <= 0) return false; // Wrist on or behind the waist axis
  float waistOffset = atan2f(wristY, wristX);
  ty -= waistOffset; // Tip yaw, now relative to the arm plane

  // 2. Shoulder and elbow, as a 2-link arm in the vertical plane.
  //    The elbow displacement turns with the forearm, so the elbow-wrist line
  //    has a fixed length and a fixed angle over the forearm.
  float r = sqrtf(wristX * wristX + wristY * wristY) - WAIST_FRONT_DISPLACEMENT;
  float z = wristZ - WAIST_HEIGHT;
  float reach = sqrtf(r * r + z * z);
  float link1 = ARM_LENGTH;
  float link2 = sqrtf((float)SHOULDER_LENGTH * SHOULDER_LENGTH + (float)SHOULDER_UP_DISPLACEMENT * SHOULDER_UP_DISPLACEMENT);
  float link2Offset = atan2f(SHOULDER_UP_DISPLACEMENT, SHOULDER_LENGTH);
  if (reach < 1 || reach > link1 + link2 || reach < fabsf(link1 - link2)) return false;

  float cosShoulder = (link1 * link1 + reach * reach - link2 * link2) / (2 * link1 * reach);
  float shoulderPitch = atan2f(z, r) + acosf(constrain(cosShoulder, -1.0f, 1.0f)); // Elbow up
  float forearmPitch = atan2f(z - link1 * sinf(shoulderPitch), r - link1 * cosf(shoulderPitch)) - link2Offset;

  // 3. Tip axes in the arm plane's frame (x forward, y left, z up)
  float tipX[3] = { cosf(ty) * cosf(tp), sinf(ty) * cosf(tp), sinf(tp) };
  float tipY[3] = {
    -cosf(tr) * sinf(ty) - sinf(tr) * cosf(ty) * sinf(tp),
     cosf(tr) * cosf(ty) - sinf(tr) * sinf(ty) * sinf(tp),
     sinf(tr) * cosf(tp)
  };
  float tipZ[3] = {
     sinf(tr) * sinf(ty) - cosf(tr) * cosf(ty) * sinf(tp),
    -sinf(tr) * cosf(ty) - cosf(tr) * sinf(ty) * sinf(tp),
     cosf(tr) * cosf(tp)
  };

  // 4. The same axes seen from the forearm (only the terms needed).
  //    mAB = component A of tip axis B, with 0 = x, 1 = y, 2 = z
  float cf = cosf(forearmPitch);
  float sf = sinf(forearmPitch);
  float m00 =  cf * tipX[0] + sf * tipX[2];
  float m01 =  cf * tipY[0] + sf * tipY[2];
  float m02 =  cf * tipZ[0] + sf * tipZ[2];
  float m10 =  tipX[1];
  float m11 =  tipY[1];
  float m20 = -sf * tipX[0] + cf * tipX[2];
  float m21 = -sf * tipY[0] + cf * tipY[2];

  // 5. Wrist: forearm roll -> wrist pitch -> wrist roll
  float sinPitch = sqrtf(m10 * m10 + m20 * m20);
  float wristPitch = atan2f(sinPitch, m00);
  float forearmRoll, wristRoll;
  if (sinPitch < 0.001f) {
    // Wrist straight: both rolls share an axis, so only the wrist one is used
    forearmRoll = 0;
    wristRoll = atan2f(m21, m11);
  } else {
    forearmRoll = atan2f(-m10, m20);
    wristRoll = atan2f(-m01, -m02);
  }

  servos[WAIST]    = ikToServo(WAIST, pose.v[YAW] + waistOffset * RAD_TO_DEG);
  servos[SHOULDER] = angleToServo(SHOULDER_TABLE, SHOULDER_TABLE_SIZE, shoulderPitch * RAD_TO_DEG);
  servos[ELBOW]    = elbowServoDegree(servos[SHOULDER], forearmPitch * RAD_TO_DEG);
  if (!inLimits(WAIST, servos[WAIST]) || !inLimits(SHOULDER, servos[SHOULDER]) ||
      !inLimits(ELBOW, servos[ELBOW])) {
    return false;
  }

  // 6. The wrist has two equivalent solutions: use the first one within limits
  float rollDeg = forearmRoll * RAD_TO_DEG;
  float pitchDeg = wristPitch * RAD_TO_DEG;
  float wristRollDeg = wristRoll * RAD_TO_DEG;

  for (int attempt = 0; attempt < 2; attempt++) {
    servos[FOREARM]     = ikToServo(FOREARM, rollDeg);
    servos[WRIST_PITCH] = ikToServo(WRIST_PITCH, pitchDeg);
    servos[WRIST_ROLL]  = ikToServo(WRIST_ROLL, wristRollDeg);
    if (inLimits(FOREARM, servos[FOREARM]) && inLimits(WRIST_PITCH, servos[WRIST_PITCH]) &&
        inLimits(WRIST_ROLL, servos[WRIST_ROLL])) {
      return true;
    }

    // Other solution: turn both rolls 180 degrees and bend the wrist the other way
    rollDeg += (rollDeg > 0) ? -180 : 180;
    pitchDeg = -pitchDeg;
    wristRollDeg += (wristRollDeg > 0) ? -180 : 180;
  }
  return false;
}


/* Sets the servo targets for the pose, and remembers it as currentPose.
   Returns false and changes nothing if the arm can't reach it. */
bool moveArmTo(const ArmPose& pose) {
  for (uint8_t i = 0; i < POSE_AXES; i++) {
    if (!isfinite(pose.v[i])) return false;
  }
  int servos[SERVOCUANTITY];
  if (!runIK(pose, servos)) return false;

  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) target[joint] = servos[joint];
  currentPose = pose;
  return true;
}

/* Converts an IK angle to the servo degree, for the joints with a linear mapping */
int ikToServo(uint8_t joint, float angle) {
  return JOINTS[joint].zero + JOINTS[joint].dir * (int)lroundf(angle);
}

/* Returns whether the servo degree is within the joint's limits */
bool inLimits(uint8_t joint, int degree) {
  return degree >= JOINTS[joint].minDeg && degree <= JOINTS[joint].maxDeg;
}

/* Returns the servo degree for an angle, interpolating in the table.
   Outside the table it returns a degree just past its ends, so limit checks reject it. */
int angleToServo(const AnglePoint* table, uint8_t size, float angle) {
  int step = (table[size - 1].servo > table[0].servo) ? 1 : -1; // Servo direction down the table
  if (angle < table[0].angle) return table[0].servo - step;
  for (uint8_t i = 1; i < size; i++) {
    const AnglePoint& a = table[i - 1];
    const AnglePoint& b = table[i];
    if (angle <= b.angle) {
      float t = (angle - a.angle) / (float)(b.angle - a.angle);
      return (int)lroundf(a.servo + t * (b.servo - a.servo));
    }
  }
  return table[size - 1].servo + step;
}

/* Returns the angle for a servo degree, interpolating in the table. Clamped to its ends. */
float servoToAngle(const AnglePoint* table, uint8_t size, int servo) {
  int step = (table[size - 1].servo > table[0].servo) ? 1 : -1; // Servo direction down the table
  if ((servo - table[0].servo) * step <= 0) return table[0].angle;
  for (uint8_t i = 1; i < size; i++) {
    const AnglePoint& a = table[i - 1];
    const AnglePoint& b = table[i];
    if ((servo - b.servo) * step <= 0) {
      float t = (servo - a.servo) / (float)(b.servo - a.servo);
      return a.angle + t * (b.angle - a.angle);
    }
  }
  return table[size - 1].angle;
}

/* Returns the elbow servo degree for a forearm pitch (degrees from the horizontal),
   given the shoulder servo degree. Outside ELBOW_TABLE it returns a degree past the limits. */
int elbowServoDegree(int shoulder, float forearmPitch) {
  // The shoulder drags the forearm along, compared to where ELBOW_TABLE was measured
  float shoulderPitch = servoToAngle(SHOULDER_TABLE, SHOULDER_TABLE_SIZE, shoulder);
  float tablePitch = servoToAngle(SHOULDER_TABLE, SHOULDER_TABLE_SIZE, ELBOW_TABLE_SHOULDER_SERVO);
  float shift = ELBOW_SHOULDER_COUPLING * (shoulderPitch - tablePitch);
  return angleToServo(ELBOW_TABLE, ELBOW_TABLE_SIZE, forearmPitch - shift);
}

// ============================================
//    target -> SERVOS
// ============================================

/* Moves servoPos one step towards target, at SERVO_SPEED. All moving joints arrive
   together. In low amp mode, only the first group of joints not yet there moves. */
void updateMotion() {
  int group = -1; // -1: all groups
  if (lowAmpMode) {
    for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
      if (fabsf(target[joint] - servoPos[joint]) >= 0.01f && (group < 0 || JOINT_GROUP[joint] < group)) {
        group = JOINT_GROUP[joint];
      }
    }
  }

  float longest = 0;
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    if (group >= 0 && JOINT_GROUP[joint] != group) continue;
    longest = max(longest, fabsf(target[joint] - servoPos[joint]));
  }
  if (longest < 0.01f) return;

  float maxStep = SERVO_SPEED * MOTION_INTERVAL_MS / 1000.0f;
  float fraction = min(1.0f, maxStep / longest);
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    if (group >= 0 && JOINT_GROUP[joint] != group) continue;
    servoPos[joint] += (target[joint] - servoPos[joint]) * fraction;
  }
}

/* Writes servoPos to the servos */
void writeServos() {
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    writeServo(SERVO_CHANNELS[joint], servoPos[joint]);
  }
}

/* Writes an absolute degree to a single PCA9685 channel */
void writeServo(uint8_t channel, float degree) {
  pwm.setPWM(channel, 0, degreeToPulse(degree));
}

/* Converts degrees (0-180) to a PCA9685 pulse length count */
int degreeToPulse(float degree) {
  return (int)lroundf(SERVOMIN + degree * (SERVOMAX - SERVOMIN) / 180.0f);
}
