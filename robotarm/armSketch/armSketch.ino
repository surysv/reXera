/*

This is a very early testing sketch to get the arm working.
Do not use in prod.

*/


#include <Wire.h>
#include <Adafruit_PWMServoDriver.h>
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
#define WRIST_LENGTH 35              // Wrist pitch axis to tip

// Measured servo degree -> joint angle pairs. Between points the code interpolates.
// The angle must increase down the table; the servo must go the same way all along
// (all increasing or all decreasing).
struct AnglePoint {
  int servo;
  int angle; // Degrees from the horizontal, positive up
};

// Upper arm pitch (90 = vertical, more = leaning back), measured with the phone (2026-12-02).
// Increasing the servo leans the arm forward. 90 and above hits the mechanics.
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

// Servo limits: the ends of ELBOW_TABLE (40 hits the mechanics)
#define ELBOW_SERVO_MIN 55
#define ELBOW_SERVO_MAX 140

// Smooth movement
#define MOTION_INTERVAL_MS 20    // Time between servo updates
#define SERVO_SPEED        60.0f // Average speed of the joint that moves furthest (degrees/s)
#define MIN_MOVE_MS        200   // Shortest time a move can take

// Low amp mode: move at most LOW_AMP_MAX_SERVOS servos at a time, to limit the current draw
#define LOW_AMP_MAX_SERVOS 2
bool lowAmpMode = true;

// Test sequence
#define TEST_HOLD_MS 1000 // Wait at each pose before going to the next one

// Serial commands
#define SERIAL_LINE_LENGTH 80

#define DEBUG_MODE 1

// 1 = at startup, check the PCA9685 and move a couple of servos directly, skipping IK and smoothing
#define RAW_SERVO_TEST 1

#if DEBUG_MODE
  #define DEBUG_PRINT(x) Serial.println(x)
  #define DEBUG_PRINTVAL(x, y) { Serial.print(x); Serial.println(y); }
#else
  #define DEBUG_PRINT(x)
  #define DEBUG_PRINTVAL(x, y)
#endif

// Joint IDs, used to select a field of armState
enum Joint : uint8_t {
  WAIST,
  SHOULDER,
  ELBOW,
  FOREARM,
  WRIST_PITCH,
  WRIST_ROLL
};

// PCA9685 output channel each joint is wired to
#define WAIST_CHANNEL       0
#define SHOULDER_CHANNEL    1
#define ELBOW_CHANNEL       2
#define FOREARM_CHANNEL     3
#define WRIST_PITCH_CHANNEL 4
#define WRIST_ROLL_CHANNEL  5

const uint8_t SERVO_CHANNELS[SERVOCUANTITY] = {
  WAIST_CHANNEL, SHOULDER_CHANNEL, ELBOW_CHANNEL,
  FOREARM_CHANNEL, WRIST_PITCH_CHANNEL, WRIST_ROLL_CHANNEL
};

// Limits apply to the setJoint() input: relative for the elbow, absolute for the rest.
// IK converts its angles to that input with: zero + dir * angle
struct JointConfig {
  int minDeg;
  int maxDeg;
  int zero; // Input when the IK angle is 0
  int dir;  // 1 or -1
};

// Indexed by Joint. Measured on the real arm with the "j" command (2026-12-02).
// IK angles: yaw is positive to the left (seen from above), pitch is positive up,
// roll is positive counterclockwise seen from the tip.
// Shoulder and elbow pitch are measured from the horizontal. The rest are 0 when
// the wrist is in line with the forearm and not rolled.
const JointConfig JOINTS[SERVOCUANTITY] = {
  {   0, 180,   0,  1 }, // WAIST: 0 = forward, 90 = ~95 deg left
  {  20,  80,   0,  1 }, // SHOULDER: limits are servo degrees (ends of SHOULDER_TABLE). zero and dir unused
  { -71,  30,   0,  1 }, // ELBOW: forearm pitch. Its servo comes from ELBOW_TABLE, see elbowServoDegree()
  {   0, 180, 120,  1 }, // FOREARM: 120 = not rolled, lower = clockwise seen from the tip
  {   0, 180,  90, -1 }, // WRIST_PITCH: 90 = straight, 0 = up
  {   0, 180, 120,  1 }  // WRIST_ROLL: 90 = ~30 deg clockwise. TODO: direction assumed same as FOREARM
};

// Absolute servo angles (degrees)
struct ArmStruct {
  int waist;
  int shoulder;
  int elbow;
  int forearm;
  int wristPitch;
  int wristRoll;
};

// Tip position and orientation, as used by runIK()
struct ArmPose {
  float yaw;
  float height;
  float distance;
  float tipYaw;
  float tipPitch;
  float tipRoll;
};

// Data flow:
//   readSerialCommand() / runTestSequence() -> runIK() -> setJoint() -> armState (target)
//   armState -> updateMotion() -> servoPos (smoothed) -> writeServos()
// Only writeServos() sends positions to the servos.
ArmStruct armState;

// Last relative elbow angle, kept so the elbow can be recalculated when the shoulder moves
int elbowRelative = 0;

// Where each servo is right now (degrees), indexed by Joint
float servoPos[SERVOCUANTITY];

// Current move, from moveFrom to moveTo. moveGoal is armState when the move started.
float moveFrom[SERVOCUANTITY];
float moveTo[SERVOCUANTITY];
int moveGoal[SERVOCUANTITY];
unsigned long moveStartMs = 0;
unsigned long moveDurationMs = 0;
bool moving = false;

// Test: go to a pose, tilt the camera to both sides, then go to another pose.
// Format: yaw, height, distance, tipYaw, tipPitch, tipRoll
const ArmPose TEST_POSES[] = {
  { 90, 190, 200, 0,   0,   0 }, // Pose A
  { 90, 190, 200, 0,   0,  30 }, // Tilt camera to one side
  { 90, 190, 200, 0,   0, -30 }, // Tilt camera to the other side
  { 90, 190, 200, 0,   0,   0 }, // Pose A
  { 60, 170, 180, 0, -45,   0 }  // Pose B
};
const uint8_t TEST_POSE_COUNT = sizeof(TEST_POSES) / sizeof(TEST_POSES[0]);
uint8_t testStep = 0;  // Next test pose. TEST_POSE_COUNT when finished or cancelled.
bool testHolding = false;
unsigned long testHoldStartMs = 0;

char serialLine[SERIAL_LINE_LENGTH];
uint8_t serialLength = 0;
bool serialOverflow = false;

// Called this way to use the default address 0x40
Adafruit_PWMServoDriver pwm = Adafruit_PWMServoDriver();

unsigned long lastMotionMs = 0;

// ============================================
//    SETUP
// ============================================

void setup() {
  Serial.begin(115200);
#if RAW_SERVO_TEST
  delay(3000); // Time to open the Serial Monitor before the test prints anything
#endif
  DEBUG_PRINT("INITIALIZING..........................");

  // Initialize I2C pins explicitly for ESP32 D1 Mini (SDA = 21, SCL = 22)
  Wire.begin(21, 22);

  pwm.begin();

  // In theory the PCA9685 has a 50Hz clock, but in practice it can vary.
  // Setting it slightly lower or higher can help calibrate servos.
  pwm.setPWMFreq(60);  // Analog servos run at ~60 Hz updates

  // The servos' start position is unknown, so go straight to the default position
  setDefaultPosition();
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    servoPos[joint] = armStateDegree(joint);
  }
  writeServos();

#if RAW_SERVO_TEST
  rawServoTest();
#endif

  Serial.println("Ready. Send: yaw height distance tipYaw tipPitch tipRoll");
}

#if RAW_SERVO_TEST
/* Hardware check: reports whether the PCA9685 answers on I2C, then moves the
   wrist roll and the waist a little by writing to their channels directly. */
void rawServoTest() {
  Serial.println("[RawTest] Looking for the PCA9685 at 0x40...");
  Wire.beginTransmission(0x40);
  if (Wire.endTransmission() == 0) {
    Serial.println("[RawTest] PCA9685 found");
  } else {
    Serial.println("[RawTest] PCA9685 NOT found: check SDA=21, SCL=22, VCC and GND");
  }

  // Wrist roll: 90 -> 60 -> 120 -> 90 (light joint, no load)
  const int rollSteps[] = { 60, 120, 90 };
  for (int deg : rollSteps) {
    Serial.print("[RawTest] Wrist roll -> ");
    Serial.println(deg);
    writeServo(WRIST_ROLL_CHANNEL, deg);
    delay(1000);
  }

  // Waist: 0 -> 20 -> 0
  const int waistSteps[] = { 20, 0 };
  for (int deg : waistSteps) {
    Serial.print("[RawTest] Waist -> ");
    Serial.println(deg);
    writeServo(WAIST_CHANNEL, deg);
    delay(1000);
  }
  Serial.println("[RawTest] Done");
}
#endif

// ============================================
//    MAIN LOOP
// ============================================

void loop() {
  // 1. Write the new values to armState
  readSerialCommand();
  runTestSequence();

  // 2. Move the servos towards armState
  if (millis() - lastMotionMs >= MOTION_INTERVAL_MS) {
    lastMotionMs = millis();
    updateMotion();
    writeServos();
  }
}

// ============================================
//    COMMANDS AND TEST -> armState
// ============================================

/* Reads lines from serial and moves the arm to the pose in each one.
   Format: "yaw height distance tipYaw tipPitch tipRoll", separated by spaces or commas.
   A command cancels the test sequence. */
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
      continue;
    }

    if (serialLine[0] == 'j') {
      testStep = TEST_POSE_COUNT; // Stop the test
      runJointCommand(serialLine + 1);
      continue;
    }

    ArmPose pose;
    if (!parsePose(serialLine, pose)) {
      if (serialLine[0] != '\0') {
        Serial.println("ERR expected: yaw height distance tipYaw tipPitch tipRoll");
      }
      continue;
    }

    testStep = TEST_POSE_COUNT; // Stop the test
    Serial.println(moveArmTo(pose) ? "OK" : "ERR pose out of reach");
  }
}

/* Calibration command "j <joint> <servo degrees>": moves one servo, skipping the IK.
   joint: 0 waist, 1 shoulder, 2 elbow, 3 forearm, 4 wrist pitch, 5 wrist roll.
   The degree is the raw servo angle (absolute, also for the elbow), within the servo limits. */
void runJointCommand(const char* text) {
  char* end;
  long joint = strtol(text, &end, 10);
  if (end == text || joint < 0 || joint >= SERVOCUANTITY) {
    Serial.println("ERR expected: j <joint 0-5> <servo degrees>");
    return;
  }
  text = end;
  long degree = strtol(text, &end, 10);
  if (end == text) {
    Serial.println("ERR expected: j <joint 0-5> <servo degrees>");
    return;
  }

  int minDeg = (joint == ELBOW) ? ELBOW_SERVO_MIN : JOINTS[joint].minDeg;
  int maxDeg = (joint == ELBOW) ? ELBOW_SERVO_MAX : JOINTS[joint].maxDeg;
  int servoDeg = constrain(degree, minDeg, maxDeg);

  switch (joint) {
    case WAIST:       armState.waist = servoDeg; break;
    case SHOULDER:    armState.shoulder = servoDeg; break;
    case ELBOW:       armState.elbow = servoDeg; break;
    case FOREARM:     armState.forearm = servoDeg; break;
    case WRIST_PITCH: armState.wristPitch = servoDeg; break;
    case WRIST_ROLL:  armState.wristRoll = servoDeg; break;
  }
  // Keep the relative elbow angle in sync with the servos, as setDefaultPosition() does
  elbowRelative = elbowRelativeFromServos(armState.shoulder, armState.elbow);

  Serial.print("OK joint ");
  Serial.print(joint);
  Serial.print(" -> ");
  Serial.println(servoDeg);
}

/* Reads 6 numbers from text into pose. Returns false if text isn't exactly 6 numbers. */
bool parsePose(const char* text, ArmPose& pose) {
  float values[6];

  for (uint8_t i = 0; i < 6; i++) {
    char* end;
    values[i] = strtof(text, &end);
    if (end == text) return false;
    text = end;
    while (*text == ' ' || *text == '\t' || *text == ',') text++;
  }
  if (*text != '\0') return false;

  pose.yaw      = values[0];
  pose.height   = values[1];
  pose.distance = values[2];
  pose.tipYaw   = values[3];
  pose.tipPitch = values[4];
  pose.tipRoll  = values[5];
  return true;
}

/* Sets the given pose as the target in armState. The arm then moves there smoothly. */
bool moveArmTo(const ArmPose& pose) {
  return runIK(pose.yaw, pose.height, pose.distance, pose.tipYaw, pose.tipPitch, pose.tipRoll);
}

/* Goes through TEST_POSES, waiting TEST_HOLD_MS after reaching each one */
void runTestSequence() {
  if (testStep >= TEST_POSE_COUNT || !isAtTarget()) return;

  if (!testHolding) {
    testHolding = true;
    testHoldStartMs = millis();
    return;
  }
  if (millis() - testHoldStartMs < TEST_HOLD_MS) return;

  testHolding = false;
  DEBUG_PRINTVAL("[Test] Pose ", testStep);
  if (!moveArmTo(TEST_POSES[testStep])) {
    Serial.print("[Test] Pose out of reach: ");
    Serial.println(testStep);
  }
  testStep++;
}

// ============================================
//    VALUES -> armState
// ============================================

/*
  Calculates the joints needed to place the tip and writes them to armState.

  yaw:      direction of the tip around the waist axis (degrees)
  height:   height of the tip above the base (mm)
  distance: horizontal distance from the waist axis to the tip (mm)
  tipYaw, tipPitch, tipRoll: tip orientation (degrees), applied in that order.
    At 0, 0, 0 the tip points horizontally outwards, along the given yaw.

  Returns false and leaves armState untouched if the pose can't be reached.
  Doesn't move the servos: call writeServos() afterwards.
*/
bool runIK(float yaw, float height, float distance, float tipYaw, float tipPitch, float tipRoll) {
  float ty = tipYaw * DEG_TO_RAD;
  float tp = tipPitch * DEG_TO_RAD;
  float tr = tipRoll * DEG_TO_RAD;

  // 1. Step back from the tip to the wrist center.
  //    If the tip points sideways, the waist must turn to face the wrist, not the tip.
  float wristX = distance - WRIST_LENGTH * cosf(tp) * cosf(ty);
  float wristY = -WRIST_LENGTH * cosf(tp) * sinf(ty);
  float wristZ = height - WRIST_LENGTH * sinf(tp);
  if (wristX <= 0) {
    DEBUG_PRINT("[IK] Wrist would be on or behind the waist axis");
    return false;
  }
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

  if (reach < 1 || reach > link1 + link2 || reach < fabsf(link1 - link2)) {
    DEBUG_PRINT("[IK] Wrist position out of reach");
    return false;
  }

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

  int waist    = ikToJoint(WAIST, yaw + waistOffset * RAD_TO_DEG);
  int shoulder = angleToServo(SHOULDER_TABLE, SHOULDER_TABLE_SIZE, shoulderPitch * RAD_TO_DEG);
  int elbow    = ikToJoint(ELBOW, forearmPitch * RAD_TO_DEG);

  int elbowServo = elbowServoDegree(shoulder, elbow);
  if (!inLimits(WAIST, waist) || !inLimits(SHOULDER, shoulder) || !inLimits(ELBOW, elbow) ||
      elbowServo < ELBOW_SERVO_MIN || elbowServo > ELBOW_SERVO_MAX) {
    DEBUG_PRINT("[IK] Waist, shoulder or elbow out of limits");
    return false;
  }

  // 6. The wrist has two equivalent solutions: use the first one within limits
  float rollDeg = forearmRoll * RAD_TO_DEG;
  float pitchDeg = wristPitch * RAD_TO_DEG;
  float wristRollDeg = wristRoll * RAD_TO_DEG;

  for (int attempt = 0; attempt < 2; attempt++) {
    int forearm = ikToJoint(FOREARM, rollDeg);
    int pitch   = ikToJoint(WRIST_PITCH, pitchDeg);
    int roll    = ikToJoint(WRIST_ROLL, wristRollDeg);

    if (inLimits(FOREARM, forearm) && inLimits(WRIST_PITCH, pitch) && inLimits(WRIST_ROLL, roll)) {
      setJoint(WAIST, waist);
      setJoint(SHOULDER, shoulder);
      setJoint(ELBOW, elbow);
      setJoint(FOREARM, forearm);
      setJoint(WRIST_PITCH, pitch);
      setJoint(WRIST_ROLL, roll);
      return true;
    }

    // Other solution: turn both rolls 180 degrees and bend the wrist the other way
    rollDeg += (rollDeg > 0) ? -180 : 180;
    pitchDeg = -pitchDeg;
    wristRollDeg += (wristRollDeg > 0) ? -180 : 180;
  }

  DEBUG_PRINT("[IK] Wrist out of limits");
  return false;
}

/* Converts an IK angle to the degree setJoint() expects for that joint */
int ikToJoint(uint8_t joint, float angle) {
  return JOINTS[joint].zero + JOINTS[joint].dir * (int)lroundf(angle);
}

/* Directly writes the default position into armState */
void setDefaultPosition() {
  DEBUG_PRINT("[Init] Setting default position...");
  armState.waist      = 0;
  armState.shoulder   = 30;
  armState.elbow      = 120;
  armState.forearm    = 90;
  armState.wristPitch = 180;
  armState.wristRoll  = 90;

  // Keep the relative angle in sync with the absolute values above
  elbowRelative = elbowRelativeFromServos(armState.shoulder, armState.elbow);
}

/* Applies the joint's constraints to the given degree and writes the absolute degree to armState.
   The elbow degree is relative (can be negative), the rest are absolute. */
void setJoint(uint8_t joint, int degree) {
  DEBUG_PRINTVAL("[setJoint] Joint: ", joint);
  DEBUG_PRINTVAL("[setJoint] Input Degree: ", degree);

  if (joint >= SERVOCUANTITY) {
    DEBUG_PRINT("[setJoint] Invalid joint");
    return;
  }

  int constrainedDeg = constrain(degree, JOINTS[joint].minDeg, JOINTS[joint].maxDeg);

  DEBUG_PRINTVAL("[setJoint] Constrained Deg: ", constrainedDeg);

  switch (joint) {
    case WAIST:       armState.waist = constrainedDeg; break;
    case SHOULDER:
      armState.shoulder = constrainedDeg;
      updateElbow(); // The elbow servo angle depends on the shoulder
      break;
    case ELBOW:
      elbowRelative = constrainedDeg;
      updateElbow();
      break;
    case FOREARM:     armState.forearm = constrainedDeg; break;
    case WRIST_PITCH: armState.wristPitch = constrainedDeg; break;
    case WRIST_ROLL:  armState.wristRoll = constrainedDeg; break;
  }
  DEBUG_PRINT("[setJoint] finished operation.");
}

/* Recalculates the absolute elbow degree in armState from the shoulder and the relative elbow angle */
void updateElbow() {
  int servoDeg = elbowServoDegree(armState.shoulder, elbowRelative);
  armState.elbow = constrain(servoDeg, ELBOW_SERVO_MIN, ELBOW_SERVO_MAX);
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

/* How much the shoulder turns the forearm, compared to where ELBOW_TABLE was measured */
float shoulderForearmShift(int shoulder) {
  float pitch = servoToAngle(SHOULDER_TABLE, SHOULDER_TABLE_SIZE, shoulder);
  float tablePitch = servoToAngle(SHOULDER_TABLE, SHOULDER_TABLE_SIZE, ELBOW_TABLE_SHOULDER_SERVO);
  return ELBOW_SHOULDER_COUPLING * (pitch - tablePitch);
}

/* Returns the absolute elbow servo degree, before applying the servo limits.
   shoulder: shoulder servo degree. relative: forearm pitch from the horizontal (ELBOW input).
   Outside ELBOW_TABLE it returns a degree just past the servo limits, so the IK rejects it. */
int elbowServoDegree(int shoulder, int relative) {
  float forearm = relative - shoulderForearmShift(shoulder); // Same pitch with the upper arm vertical
  return angleToServo(ELBOW_TABLE, ELBOW_TABLE_SIZE, forearm);
}

/* The inverse of elbowServoDegree(): the forearm pitch for the given servo degrees */
int elbowRelativeFromServos(int shoulder, int elbow) {
  float forearm = servoToAngle(ELBOW_TABLE, ELBOW_TABLE_SIZE, elbow);
  return (int)lroundf(forearm + shoulderForearmShift(shoulder));
}

/* Returns whether the given setJoint() degree is within the joint's limits */
bool inLimits(uint8_t joint, int degree) {
  return degree >= JOINTS[joint].minDeg && degree <= JOINTS[joint].maxDeg;
}

/* Returns the target servo degree for the given joint from armState */
int armStateDegree(uint8_t joint) {
  switch (joint) {
    case WAIST:       return armState.waist;
    case SHOULDER:    return armState.shoulder;
    case ELBOW:       return armState.elbow;
    case FOREARM:     return armState.forearm;
    case WRIST_PITCH: return armState.wristPitch;
    case WRIST_ROLL:  return armState.wristRoll;
  }
  return 0;
}

// ============================================
//    armState -> SERVOS
// ============================================

/* Moves servoPos one step towards armState. Each move speeds up and slows down
   smoothly, and all the joints in a move arrive at the same time.
   In low amp mode, joints move in groups of LOW_AMP_MAX_SERVOS. */
void updateMotion() {
  // If the target changed, start a new move from where the servos are now
  if (moving && targetChanged()) moving = false;
  if (!moving && !startMove()) return;

  float t = (millis() - moveStartMs) / (float)moveDurationMs;
  if (t >= 1) {
    t = 1;
    moving = false;
  }
  float eased = t * t * (3 - 2 * t); // Smoothstep: starts and ends with zero speed

  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    servoPos[joint] = moveFrom[joint] + (moveTo[joint] - moveFrom[joint]) * eased;
  }
}

/* Starts a move towards armState. Returns false if the servos are already there. */
bool startMove() {
  uint8_t count = 0;
  float longest = 0;

  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    moveGoal[joint] = armStateDegree(joint);
    moveFrom[joint] = servoPos[joint];
    moveTo[joint] = servoPos[joint];

    float distance = fabsf(moveGoal[joint] - servoPos[joint]);
    if (distance < 0.01f) continue;                                // Already there
    if (lowAmpMode && count >= LOW_AMP_MAX_SERVOS) continue;       // Moves in a later group

    moveTo[joint] = moveGoal[joint];
    count++;
    if (distance > longest) longest = distance;
  }
  if (count == 0) return false;

  moveDurationMs = max((unsigned long)(longest / SERVO_SPEED * 1000), (unsigned long)MIN_MOVE_MS);
  moveStartMs = millis();
  moving = true;
  return true;
}

/* Returns whether armState changed since the current move started */
bool targetChanged() {
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    if (armStateDegree(joint) != moveGoal[joint]) return true;
  }
  return false;
}

/* Returns whether every servo has reached armState */
bool isAtTarget() {
  if (moving) return false;
  for (uint8_t joint = 0; joint < SERVOCUANTITY; joint++) {
    if (fabsf(armStateDegree(joint) - servoPos[joint]) >= 0.01f) return false;
  }
  return true;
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
