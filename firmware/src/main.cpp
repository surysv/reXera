#include <Arduino.h>
#include <Adafruit_NeoPixel.h>
#include "servo_controller.h"
#include <stdlib.h>
#include <string.h>
#include <esp_system.h>

// ======================================================
// USB SERIAL
// ======================================================

#define BAUDRATE 115200

// Format:
// throttle,steering\n
//
// Range:
// throttle: -100 ... +100
// steering: -100 ... +100
//
// Examples:
//
//  100,0     -> forward
// -100,0     -> backward
//   50,30    -> forward while turning
//   50,-30   -> forward while turning to the other side
//    0,100   -> rotate in place
//    0,-100  -> rotate in place to the other side
//    0,0     -> stop


// ======================================================
// LED
// ======================================================

// Onboard RGB LED of the ESP32-S3-DevKitC-1 v1.1 (GPIO 38).
// On v1.0 boards it is GPIO 48.
#define LED_PIN 48
#define NUM_LEDS 1

Adafruit_NeoPixel leds(
  NUM_LEDS,
  LED_PIN,
  NEO_GRB + NEO_KHZ800
);


// ======================================================
// MOTOR PINS
// ======================================================

// M1 = rear left
#define M1_HA 17
#define M1_HB 18
#define M1_LA 15
#define M1_LB 16

// M2 = rear right
#define M2_HA 40
#define M2_HB 37
#define M2_LA 36
#define M2_LB 35

// M3 = front left
#define M3_HA 7
#define M3_HB 6
#define M3_LA 5
#define M3_LB 4

// M4 = front right
#define M4_HA 1
#define M4_HB 2
#define M4_LA 42
#define M4_LB 41


// ======================================================
// MOTOR DIRECTION
// ======================================================
//
//  1 = normal direction
// -1 = reversed direction
//
// If a motor spins the wrong way,
// just change 1 to -1.
//

#define M1_DIR  1
#define M2_DIR -1
#define M3_DIR  1
#define M4_DIR  1


// ======================================================
// MOTOR PERFORMANCE CONFIGURATION
// ======================================================

// Máximo PWM permitido: aproximadamente 90 % de 255.
constexpr int MOTOR_PWM_LIMIT = 230;

// Velocidad máxima para avance y retroceso.
int velocidadLinealMax = 230;

// Potencia máxima destinada al giro.
int velocidadGiroMax = 170;


// ======================================================
// PROGRESSIVE MOTOR CONTROL
// ======================================================

// Velocidades actuales de ambos lados.
int velocidadActualIzquierda = 0;
int velocidadActualDerecha = 0;

// Actualización de rampas a 100 Hz.
constexpr uint32_t MOTOR_UPDATE_INTERVAL_MS = 10;

// Aceleración normal.
constexpr int MOTOR_ACCEL_STEP = 15;

// Desaceleración más rápida.
constexpr int MOTOR_DECEL_STEP = 20;

// Temporización.
uint32_t lastMotorUpdate = 0;

// Parada inmediata: STOP o watchdog.
bool hardStopRequested = false;

// Últimas órdenes de movimiento recibidas.
int throttle = 0;
int steering = 0;

// Buffer de entrada serie.
String mensaje = "";

// Control de líneas demasiado largas.
bool discardSerialLine = false;

// Indica que se ha recibido una línea demasiado larga.
// Se descarta hasta recibir el siguiente salto de línea.
bool discardSerialLine = false;

// ======================================================
// COMMAND WATCHDOG (safety)
// ======================================================
//
// If no valid command arrives for COMMAND_TIMEOUT_MS the rover stops
// (throttle = steering = 0). Without this, the last command would be kept
// forever when the USB cable comes off or the host program crashes.
//
// Hosts must therefore RESEND the command continuously (>= 5 Hz; the
// Python example and the web app use 20 Hz). A command typed once by hand
// in the serial monitor lasts only COMMAND_TIMEOUT_MS.

#define COMMAND_TIMEOUT_MS 400

unsigned long lastCommandMs = 0;

bool hasMotionHeartbeat = false;
bool watchdogTripped = false;


// ======================================================
// DEBUG
// ======================================================

unsigned long lastPrint = 0;


// ======================================================
// BREATHING LED
// ======================================================

float brillo = 0;
float velocidadResp = 0.03;
bool subiendo = true;


// ======================================================
// TURNING LED (blinking)
// ======================================================

unsigned long lastLedMove = 0;
bool ledEncendido = false;
int ledInterval = 150;

// ======================================================
// DECORATIVE LED EFFECTS
// ======================================================

enum DecorativeLedEffect : uint8_t {

    DECOR_LED_RAINBOW = 0,
    DECOR_LED_BREATHING_PURPLE,
    DECOR_LED_COMET,
    DECOR_LED_POLICE,
    DECOR_LED_FIRE,
    DECOR_LED_TWINKLE

};

// Número de efectos disponibles.
const uint8_t DECORATIVE_LED_EFFECT_COUNT = 6;

// Duración de cada efecto.
const uint32_t DECORATIVE_LED_DURATION_MS = 6000;

// Estado del efecto actual.
bool decorativeLedActive = false;

uint8_t decorativeLedCurrentEffect = DECOR_LED_RAINBOW;

// Último efecto utilizado. Evita repetirlo consecutivamente.
uint8_t decorativeLedPreviousEffect = 255;

// Temporización.
uint32_t decorativeLedStartedMs = 0;
uint32_t decorativeLedLastFrameMs = 0;


// ======================================================
// PWM (LEDC)
// ======================================================
//
// The PlatformIO Arduino core (espressif32 v6) does not include
// analogWrite() for the ESP32-S3, so LEDC is used directly.
// One channel per PWM pin (the ESP32-S3 has 8).

const int PWM_PINS[] = {
  M1_HA, M1_HB, M2_HA, M2_HB,
  M3_HA, M3_HB, M4_HA, M4_HB
};
const int NUM_PWM = sizeof(PWM_PINS) / sizeof(PWM_PINS[0]);
const int PWM_FREQ = 1000;
const int PWM_BITS = 8;

void pwmInit() {

  for (int ch = 0; ch < NUM_PWM; ch++) {
    ledcSetup(ch, PWM_FREQ, PWM_BITS);
    ledcAttachPin(PWM_PINS[ch], ch);
  }
}

void pwmWrite(int pin, int duty) {

  for (int ch = 0; ch < NUM_PWM; ch++) {
    if (PWM_PINS[ch] == pin) {
      ledcWrite(ch, duty);
      return;
    }
  }
}


// ======================================================
// TURN ALL MOTORS OFF
// ======================================================

void apagarTodo() {

  pwmWrite(M1_HA, 0);
  pwmWrite(M1_HB, 0);
  digitalWrite(M1_LA, LOW);
  digitalWrite(M1_LB, LOW);

  pwmWrite(M2_HA, 0);
  pwmWrite(M2_HB, 0);
  digitalWrite(M2_LA, LOW);
  digitalWrite(M2_LB, LOW);

  pwmWrite(M3_HA, 0);
  pwmWrite(M3_HB, 0);
  digitalWrite(M3_LA, LOW);
  digitalWrite(M3_LB, LOW);

  pwmWrite(M4_HA, 0);
  pwmWrite(M4_HB, 0);
  digitalWrite(M4_LA, LOW);
  digitalWrite(M4_LB, LOW);
}


// ======================================================
// MOTOR FORWARD
// ======================================================

void motorAdelante(
  int HA,
  int HB,
  int LA,
  int LB,
  int velocidad
) {

  pwmWrite(HA, velocidad);
  pwmWrite(HB, 0);

  digitalWrite(LA, LOW);
  digitalWrite(LB, HIGH);
}


// ======================================================
// MOTOR BACKWARD
// ======================================================

void motorAtras(
  int HA,
  int HB,
  int LA,
  int LB,
  int velocidad
) {

  pwmWrite(HA, 0);
  pwmWrite(HB, velocidad);

  digitalWrite(LA, HIGH);
  digitalWrite(LB, LOW);
}


// ======================================================
// STOP MOTOR
// ======================================================

void motorStop(
  int HA,
  int HB,
  int LA,
  int LB
) {

  pwmWrite(HA, 0);
  pwmWrite(HB, 0);

  digitalWrite(LA, LOW);
  digitalWrite(LB, LOW);
}


// ======================================================
// MOTOR CONTROL
// ======================================================

void moverMotor(
  int HA,
  int HB,
  int LA,
  int LB,
  int velocidad
) {

  velocidad = constrain(
    velocidad,
    -MOTOR_PWM_LIMIT,
    MOTOR_PWM_LIMIT
);

  if (velocidad > 0) {

    motorAdelante(
      HA,
      HB,
      LA,
      LB,
      velocidad
    );

  }
  else if (velocidad < 0) {

    motorAtras(
      HA,
      HB,
      LA,
      LB,
      -velocidad
    );

  }
  else {

    motorStop(
      HA,
      HB,
      LA,
      LB
    );
  }
}


// ======================================================
// ORANGE LED
// ======================================================

void ledsNaranja() {

  for (int i = 0; i < NUM_LEDS; i++) {

    leds.setPixelColor(
      i,
      leds.Color(255, 80, 0)
    );
  }

  leds.show();
}


// ======================================================
// BREATHING BLUE LED
// ======================================================

void ledsAzulRespirando() {

  if (subiendo) {

    brillo += velocidadResp;

    if (brillo >= 1.0) {

      brillo = 1.0;
      subiendo = false;
    }

  }
  else {

    brillo -= velocidadResp;

    if (brillo <= 0.05) {

      brillo = 0.05;
      subiendo = true;
    }
  }

  int b = brillo * 255;

  for (int i = 0; i < NUM_LEDS; i++) {

    leds.setPixelColor(
      i,
      leds.Color(0, 0, b)
    );
  }

  leds.show();
}


// ======================================================
// TURNING LED (blinking orange)
// ======================================================

void ledsGiro() {

  if (millis() - lastLedMove < ledInterval) {
    return;
  }

  lastLedMove = millis();

  ledEncendido = !ledEncendido;

  if (ledEncendido) {

    leds.setPixelColor(
      0,
      leds.Color(255, 80, 0)
    );

  }
  else {

    leds.clear();
  }

  leds.show();
}


// ======================================================
// DECORATIVE LED HELPERS
// ======================================================

// Conversión de una posición de 0-255 a RGB.
uint32_t ledsColorWheel(uint8_t position) {

    position = 255 - position;

    if (position < 85) {
        return leds.Color(
            255 - position * 3,
            0,
            position * 3
        );
    }

    if (position < 170) {

        position -= 85;

        return leds.Color(
            0,
            position * 3,
            255 - position * 3
        );
    }

    position -= 170;

    return leds.Color(
        position * 3,
        255 - position * 3,
        0
    );
}


// Ajustar brillo de un color sin modificar el brillo
// global de la biblioteca NeoPixel.
uint32_t ledsScaleColor(
    uint8_t red,
    uint8_t green,
    uint8_t blue,
    uint8_t brightness
) {

    red = (uint16_t)red * brightness / 255;
    green = (uint16_t)green * brightness / 255;
    blue = (uint16_t)blue * brightness / 255;

    return leds.Color(red, green, blue);
}


// Aplicar un mismo color a todos los píxeles.
void ledsFill(uint32_t color) {

    for (int i = 0; i < NUM_LEDS; i++) {
        leds.setPixelColor(i, color);
    }

    leds.show();
}


// ======================================================
// EFFECT 1: RAINBOW
// ======================================================

void ledsRainbowDecorative() {

    const uint32_t now = millis();

    if (now - decorativeLedLastFrameMs < 25) {
        return;
    }

    decorativeLedLastFrameMs = now;

    const uint8_t offset =
        (uint8_t)((now - decorativeLedStartedMs) / 8);

    const uint16_t denominator =
        NUM_LEDS > 0 ? NUM_LEDS : 1;

    for (int i = 0; i < NUM_LEDS; i++) {

        const uint8_t hue =
            offset + ((uint16_t)i * 256 / denominator);

        leds.setPixelColor(
            i,
            ledsColorWheel(hue)
        );
    }

    leds.show();
}


// ======================================================
// EFFECT 2: BREATHING PURPLE
// ======================================================

void ledsBreathingPurpleDecorative() {

    const uint32_t now = millis();

    if (now - decorativeLedLastFrameMs < 20) {
        return;
    }

    decorativeLedLastFrameMs = now;

    const uint16_t phase =
        ((now - decorativeLedStartedMs) / 8) % 510;

    const uint8_t triangle =
        phase < 255 ? phase : 510 - phase;

    const uint8_t brightness =
        20 + (uint16_t)triangle * 190 / 255;

    ledsFill(
        ledsScaleColor(
            150,
            25,
            255,
            brightness
        )
    );
}


// ======================================================
// EFFECT 3: COMET
// ======================================================

void ledsCometDecorative() {

    const uint32_t now = millis();

    if (now - decorativeLedLastFrameMs < 45) {
        return;
    }

    decorativeLedLastFrameMs = now;

    if (NUM_LEDS <= 0) {
        return;
    }

    leds.clear();

    const int position =
        ((now - decorativeLedStartedMs) / 45) % NUM_LEDS;

    const uint8_t tailLength =
        min(4, NUM_LEDS - 1);

    // Crear una pequeña estela.
    for (int tail = tailLength; tail >= 1; tail--) {

        const int pixel =
            (position - tail + NUM_LEDS) % NUM_LEDS;

        const uint8_t brightness =
            220 / (tail + 1);

        leds.setPixelColor(
            pixel,
            ledsScaleColor(
                40,
                190,
                255,
                brightness
            )
        );
    }

    // Cabeza de la cometa.
    leds.setPixelColor(
        position,
        leds.Color(180, 240, 255)
    );

    leds.show();
}


// ======================================================
// EFFECT 4: POLICE
// ======================================================

void ledsPoliceDecorative() {

    const uint32_t now = millis();

    if (now - decorativeLedLastFrameMs < 170) {
        return;
    }

    decorativeLedLastFrameMs = now;

    const bool phase =
        (((now - decorativeLedStartedMs) / 170) % 2) == 0;

    for (int i = 0; i < NUM_LEDS; i++) {

        const bool redPixel =
            ((i % 2) == 0) == phase;

        leds.setPixelColor(
            i,
            redPixel
                ? leds.Color(255, 0, 0)
                : leds.Color(0, 20, 255)
        );
    }

    leds.show();
}


// ======================================================
// EFFECT 5: FIRE
// ======================================================

void ledsFireDecorative() {

    const uint32_t now = millis();

    if (now - decorativeLedLastFrameMs < 75) {
        return;
    }

    decorativeLedLastFrameMs = now;

    for (int i = 0; i < NUM_LEDS; i++) {

        const uint8_t red = random(170, 256);
        const uint8_t green = random(18, 105);
        const uint8_t blue = random(0, 8);

        leds.setPixelColor(
            i,
            leds.Color(red, green, blue)
        );
    }

    leds.show();
}


// ======================================================
// EFFECT 6: TWINKLE
// ======================================================

void ledsTwinkleDecorative() {

    const uint32_t now = millis();

    if (now - decorativeLedLastFrameMs < 180) {
        return;
    }

    decorativeLedLastFrameMs = now;

    // Fondo azul oscuro.
    for (int i = 0; i < NUM_LEDS; i++) {

        leds.setPixelColor(
            i,
            leds.Color(3, 5, 24)
        );
    }

    if (NUM_LEDS > 0) {

        // Elegir píxel aleatorio.
        const int pixel = random(0, NUM_LEDS);

        // Elegir color aleatorio.
        const uint8_t hue = random(0, 256);

        leds.setPixelColor(
            pixel,
            ledsColorWheel(hue)
        );
    }

    leds.show();
}


// ======================================================
// START RANDOM DECORATIVE EFFECT
// ======================================================

void ledsStartRandomDecorativeEffect() {

    uint8_t selected =
        (uint8_t)random(
            0,
            DECORATIVE_LED_EFFECT_COUNT
        );

    // Evitar dos efectos iguales consecutivos.
    if (selected == decorativeLedPreviousEffect) {

        selected =
            (selected + random(
                1,
                DECORATIVE_LED_EFFECT_COUNT
            )) % DECORATIVE_LED_EFFECT_COUNT;
    }

    decorativeLedPreviousEffect = selected;

    decorativeLedCurrentEffect = selected;

    decorativeLedStartedMs = millis();

    decorativeLedLastFrameMs = 0;

    decorativeLedActive = true;

    Serial.print("LED_EFFECT_STARTED,");

    Serial.println(selected);
}


// ======================================================
// UPDATE DECORATIVE EFFECT
// ======================================================

bool ledsUpdateDecorativeEffect() {

    if (!decorativeLedActive) {
        return false;
    }

    // Comprobar si ya terminó.
    if (
        millis() - decorativeLedStartedMs
        >= DECORATIVE_LED_DURATION_MS
    ) {

        decorativeLedActive = false;

        leds.clear();
        leds.show();

        Serial.println("LED_EFFECT_FINISHED");

        return false;
    }

    // Ejecutar el método correspondiente.
    switch (decorativeLedCurrentEffect) {

        case DECOR_LED_RAINBOW:

            ledsRainbowDecorative();

            break;


        case DECOR_LED_BREATHING_PURPLE:

            ledsBreathingPurpleDecorative();

            break;


        case DECOR_LED_COMET:

            ledsCometDecorative();

            break;


        case DECOR_LED_POLICE:

            ledsPoliceDecorative();

            break;


        case DECOR_LED_FIRE:

            ledsFireDecorative();

            break;


        case DECOR_LED_TWINKLE:

            ledsTwinkleDecorative();

            break;


        default:

            decorativeLedActive = false;

            return false;
    }

    return true;
}


 
// ======================================================
// STRICT INTEGER PARSER
// ======================================================

bool parseStrictInt(
    const String &value,
    long &out
) {

    String trimmed = value;
    trimmed.trim();

    if (trimmed.length() == 0) {
        return false;
    }

    const char *start = trimmed.c_str();

    char *end = nullptr;

    long parsed = strtol(start, &end, 10);

    // Rechazar cadenas sin números o con caracteres sobrantes.
    if (end == start || *end != '\0') {
        return false;
    }

    out = parsed;

    return true;
}


// ======================================================
// PARSE TWO INTEGER VALUES
// ======================================================

bool parseTwoIntegers(
    const String &line,
    const char *prefix,
    long &a,
    long &b
) {

    String body = line;

    if (prefix != nullptr) {

        if (!body.startsWith(prefix)) {
            return false;
        }

        body = body.substring(strlen(prefix));
    }

    int comma = body.indexOf(',');

    if (comma <= 0) {
        return false;
    }

    // No permitir más de una coma.
    if (body.indexOf(',', comma + 1) >= 0) {
        return false;
    }

    return
        parseStrictInt(
            body.substring(0, comma),
            a
        )
        &&
        parseStrictInt(
            body.substring(comma + 1),
            b
        );
}


// ======================================================
// PROCESS MOVEMENT COMMAND
// ======================================================

void processMovementCommand(
    const String &line
) {

    long newThrottle = 0;
    long newSteering = 0;

    // Protocolo antiguo:
    // throttle,steering

    if (
        !parseTwoIntegers(
            line,
            nullptr,
            newThrottle,
            newSteering
        )
    ) {

        Serial.println("ERROR,MOVEMENT_FORMAT");

        return;
    }

    // Validar rango.
    if (
        newThrottle < -100 ||
        newThrottle > 100 ||
        newSteering < -100 ||
        newSteering > 100
    ) {

        Serial.println("ERROR,MOVEMENT_RANGE");

        return;
    }

    throttle = (int)newThrottle;
    steering = (int)newSteering;

    // IMPORTANTE:
    // Alimentar el watchdog únicamente cuando recibimos
    // una orden de movimiento válida.

    lastCommandMs = millis();

    hasMotionHeartbeat = true;

    watchdogTripped = false;

    // Una nueva orden válida permite volver a conducir.
    hardStopRequested = false;

    Serial.print("RECEIVED -> Throttle: ");
    Serial.print(throttle);

    Serial.print(" Steering: ");
    Serial.println(steering);
}


// ======================================================
// PROCESS COMPLETE SERIAL LINE
// ======================================================

void processSerialLine(
    String line
) {

    line.trim();

    if (line.length() == 0) {
        return;
    }


    // ==================================================
    // RANDOM LED EFFECT
    // ==================================================

    if (line == "LED_RANDOM") {

        ledsStartRandomDecorativeEffect();

        Serial.println("LED_RANDOM_ACCEPTED");

        return;
    }


    // ==================================================
    // INDIVIDUAL SERVO
    // SERVO,id,angle
    // ==================================================

    if (line.startsWith("SERVO,")) {

        long servo = 0;
        long angle = 0;

        if (
            !parseTwoIntegers(
                line,
                "SERVO,",
                servo,
                angle
            )
        ) {

            Serial.println("ERROR,SERVO_FORMAT");

            return;
        }

        if (servo != 1 && servo != 2) {

            Serial.println("ERROR,SERVO_ID");

            return;
        }

        if (
            (servo == 1 &&
             (angle < 0 || angle > SERVO1_MAX_ANGLE)) ||

            (servo == 2 &&
             (angle < 0 || angle > SERVO2_MAX_ANGLE))
        ) {

            Serial.println("ERROR,SERVO_RANGE");

            return;
        }

        // Una orden manual cancela la secuencia.
        servosCancelSequence();

        if (
            servoSetAngle(
                (uint8_t)servo,
                (int)angle
            )
        ) {

            Serial.print("SERVO_ACCEPTED,");
            Serial.print(servo);
            Serial.print(',');
            Serial.println(angle);

        }

        else {

            Serial.println("ERROR,SERVO_RANGE");
        }

        return;
    }


    // ==================================================
    // AUTOMATIC SERVO SEQUENCE
    // SERVO_SEQ,wait_ms
    // ==================================================

    if (line.startsWith("SERVO_SEQ,")) {

        String waitText = line.substring(
            strlen("SERVO_SEQ,")
        );

        long waitMs = 0;

        if (
            !parseStrictInt(waitText, waitMs) ||
            waitMs < 0 ||
            waitMs > 60000
        ) {

            Serial.println("ERROR,SERVO_SEQUENCE_RANGE");

            return;
        }

        if (
            servosStartSequence(
                (uint32_t)waitMs
            )
        ) {

            Serial.print("SERVO_SEQUENCE_STARTED,");
            Serial.println(waitMs);

        }

        else {

            Serial.println("ERROR,SERVO_SEQUENCE_START");
        }

        return;
    }


    // ==================================================
    // ALL SERVOS HOME
    // ==================================================

    if (line == "SERVO_HOME") {

        servosHome();

        Serial.println("SERVO_HOME_ACCEPTED");

        return;
    }


    // ==================================================
    // ONE SERVO HOME
    // SERVO_HOME,id
    // ==================================================

    if (line.startsWith("SERVO_HOME,")) {

        String servoText = line.substring(
            strlen("SERVO_HOME,")
        );

        long servo = 0;

        if (
            !parseStrictInt(servoText, servo) ||
            (servo != 1 && servo != 2)
        ) {

            Serial.println("ERROR,SERVO_HOME_ID");

            return;
        }

        servoHome((uint8_t)servo);

        Serial.print("SERVO_HOME_ACCEPTED,");
        Serial.println(servo);

        return;
    }


    // ==================================================
    // CANCEL SERVO SEQUENCE
    // ==================================================

    if (line == "SERVO_CANCEL") {

        servosCancelSequence();

        Serial.println("SERVO_CANCEL_ACCEPTED");

        return;
    }


    // ==================================================
    // EMERGENCY STOP
    // ==================================================

    if (line == "STOP") {

        throttle = 0;
        steering = 0;

        // Parada inmediata: ignorar las rampas.
        hardStopRequested = true;

        // No mantener un watchdog antiguo pendiente.
        lastCommandMs = millis();

        hasMotionHeartbeat = true;

        watchdogTripped = false;

        // Cancelar cualquier secuencia automática.
        servosCancelSequence();

        Serial.println("STOP_ACCEPTED");

        return;
    }


    // ==================================================
    // UNKNOWN COMMAND
    // ==================================================

    // Compatibilidad con el formato antiguo de motores.
    processMovementCommand(line);
}


// ======================================================
// MOTOR SLEW RATE LIMITING
// ======================================================

// Aproxima la velocidad actual a la velocidad deseada.
// Los cambios de sentido siempre pasan primero por cero.

int approachMotorSpeed(
    int current,
    int target
) {

    bool reversing =
        current != 0 &&
        target != 0 &&
        ((current > 0) != (target > 0));

    if (reversing) {
        target = 0;
    }

    bool decelerating =
        reversing ||
        abs(target) < abs(current);

    const int step = decelerating
        ? MOTOR_DECEL_STEP
        : MOTOR_ACCEL_STEP;

    if (current < target) {

        return min(
            current + step,
            target
        );
    }

    if (current > target) {

        return max(
            current - step,
            target
        );
    }

    return current;
}


// ======================================================
// DIFFERENTIAL MIX NORMALIZATION
// ======================================================

void normalizeMotorCommands(
    int &left,
    int &right
) {

    int peak = max(
        abs(left),
        abs(right)
    );

    if (peak <= MOTOR_PWM_LIMIT) {
        return;
    }

    left = (
        (long)left * MOTOR_PWM_LIMIT
    ) / peak;

    right = (
        (long)right * MOTOR_PWM_LIMIT
    ) / peak;
}


// ======================================================
// UPDATE MOTOR RAMP
// ======================================================

void updateMotorRamp(
    int targetLeft,
    int targetRight
) {

    uint32_t now = millis();

    // STOP y watchdog tienen prioridad absoluta.
    if (hardStopRequested) {

        velocidadActualIzquierda = 0;
        velocidadActualDerecha = 0;

        hardStopRequested = false;

        lastMotorUpdate = now;

        return;
    }

    if (
        now - lastMotorUpdate <
        MOTOR_UPDATE_INTERVAL_MS
    ) {

        return;
    }

    lastMotorUpdate = now;

    velocidadActualIzquierda =
        approachMotorSpeed(
            velocidadActualIzquierda,
            targetLeft
        );

    velocidadActualDerecha =
        approachMotorSpeed(
            velocidadActualDerecha,
            targetRight
        );
}


// ======================================================
// READ USB SERIAL
// ======================================================

void leerSerial() {

    while (Serial.available()) {

        char c = (char)Serial.read();

        // Fin de línea.
        if (c == '\n') {

            if (!discardSerialLine) {

                processSerialLine(mensaje);
            }

            mensaje = "";

            discardSerialLine = false;
        }

        // Ignorar retorno de carro.
        else if (
            c != '\r' &&
            !discardSerialLine
        ) {

            // Evitar mensajes ilimitados.
            if (mensaje.length() < 64) {

                mensaje += c;
            }

            else {

                mensaje = "";

                discardSerialLine = true;

                Serial.println("ERROR,LINE_TOO_LONG");
            }
        }
    }
}


// ======================================================
// SETUP
// ======================================================

void setup() {

  Serial.begin(BAUDRATE);

  randomSeed(esp_random());
  
  // -------------------------
  // Motor pins
  // -------------------------

  pinMode(M1_HA, OUTPUT);
  pinMode(M1_HB, OUTPUT);
  pinMode(M1_LA, OUTPUT);
  pinMode(M1_LB, OUTPUT);

  pinMode(M2_HA, OUTPUT);
  pinMode(M2_HB, OUTPUT);
  pinMode(M2_LA, OUTPUT);
  pinMode(M2_LB, OUTPUT);

  pinMode(M3_HA, OUTPUT);
  pinMode(M3_HB, OUTPUT);
  pinMode(M3_LA, OUTPUT);
  pinMode(M3_LB, OUTPUT);

  pinMode(M4_HA, OUTPUT);
  pinMode(M4_HB, OUTPUT);
  pinMode(M4_LA, OUTPUT);
  pinMode(M4_LB, OUTPUT);

  // -------------------------
  // PWM and initial safety
  // -------------------------

  pwmInit();
  apagarTodo();

  // -------------------------
  // LED
  // -------------------------

  leds.begin();
  leds.clear();
  leds.show();

  // Inicializar los dos servos.
  servosInit();
  lastCommandMs = millis();
  lastMotorUpdate = millis();

// Activar watchdog desde el arranque.
// También protege las secuencias de servos si el ordenador
// pierde conexión antes de enviar una orden de movimiento.

  hasMotionHeartbeat = true;
  watchdogTripped = false;

  // -------------------------
  // Startup message
  // -------------------------

  Serial.println();
  Serial.println("Rover ready");
  Serial.println("Format: throttle,steering");
  Serial.println("Servo: SERVO,id,angle | SERVO_SEQ,wait_ms | SERVO_HOME | SERVO_CANCEL");
  Serial.println("Range: -100 to 100");
}



// ======================================================
// MAIN LOOP
// ======================================================

void loop() {

    // ==================================================
    // 1. READ SERIAL COMMANDS
    // ==================================================

    leerSerial();


    // ==================================================
    // 2. COMMAND WATCHDOG
    // ==================================================

    uint32_t now = millis();

    if (
        hasMotionHeartbeat &&
        !watchdogTripped &&
        now - lastCommandMs > COMMAND_TIMEOUT_MS
    ) {

        throttle = 0;
        steering = 0;

        // Interrumpir cualquier rampa pendiente.
        hardStopRequested = true;

        // Cancelar la secuencia de servos.
        servosCancelSequence();

        watchdogTripped = true;

        Serial.println(
            "WATCHDOG -> no command, stopped"
        );
    }


    // ==================================================
    // 3. SERVO STATE MACHINE
    // ==================================================

    // Ejecución no bloqueante.
    servosUpdate();


    // ==================================================
    // 4. LINEAR SPEED
    // ==================================================

    int velocidad = map(
        throttle,
        -100,
        100,
        -velocidadLinealMax,
        velocidadLinealMax
    );


    // ==================================================
    // 5. STEERING SPEED
    // ==================================================

    int giro = map(
        steering,
        -100,
        100,
        -velocidadGiroMax,
        velocidadGiroMax
    );


    // ==================================================
    // 6. DIFFERENTIAL MIX
    // ==================================================

    int izquierdaObjetivo =
        velocidad + giro;

    int derechaObjetivo =
        velocidad - giro;


    // ==================================================
    // 7. NORMALIZE OUTPUT
    // ==================================================

    normalizeMotorCommands(
        izquierdaObjetivo,
        derechaObjetivo
    );


    // ==================================================
    // 8. ACCELERATION / DECELERATION
    // ==================================================

    updateMotorRamp(
        izquierdaObjetivo,
        derechaObjetivo
    );


    // ==================================================
    // 9. CURRENT MOTOR SPEED
    // ==================================================

    int izquierda =
        velocidadActualIzquierda;

    int derecha =
        velocidadActualDerecha;


    // ==================================================
    // 10. MOTOR OUTPUT
    // ==================================================

    // Rear left.
    moverMotor(
        M1_HA,
        M1_HB,
        M1_LA,
        M1_LB,
        izquierda * M1_DIR
    );

    // Rear right.
    moverMotor(
        M2_HA,
        M2_HB,
        M2_LA,
        M2_LB,
        derecha * M2_DIR
    );

    // Front left.
    moverMotor(
        M3_HA,
        M3_HB,
        M3_LA,
        M3_LB,
        izquierda * M3_DIR
    );

    // Front right.
    moverMotor(
        M4_HA,
        M4_HB,
        M4_LA,
        M4_LB,
        derecha * M4_DIR
    );


    // ==================================================
    // 11. LED STATUS
    // ==================================================

    bool moviendo =
        abs(izquierda) > 5 ||
        abs(derecha) > 5;

    bool girando =
        abs(steering) > 5;


    // Los efectos decorativos tienen prioridad.
    // Cuando terminan, se recupera el estado funcional.

    if (!ledsUpdateDecorativeEffect()) {

        if (girando) {

            ledsGiro();

        }

        else if (moviendo) {

            ledsNaranja();

        }

        else {

            ledsAzulRespirando();
        }
    }


    // ==================================================
    // 12. DEBUG
    // ==================================================

    if (millis() - lastPrint >= 200) {

        lastPrint = millis();

        Serial.print("Throttle: ");
        Serial.print(throttle);

        Serial.print(" Steering: ");
        Serial.print(steering);

        Serial.print(" | Left: ");
        Serial.print(izquierda);

        Serial.print(" Right: ");
        Serial.println(derecha);
    }
}
