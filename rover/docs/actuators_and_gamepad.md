
# Servos y mando USB en XERA

## Configuración de los servos

Los parámetros se editan en `firmware/src/servo_controller.h`:

- `SERVO1_PIN`, `SERVO2_PIN`: GPIO de señal.
- `SERVO1_MAX_ANGLE` = 120 y `SERVO2_MAX_ANGLE` = 90.
- `SERVO1_HOME_ANGLE`, `SERVO2_HOME_ANGLE`: posición de origen.
- `SERVO_MIN_PULSE_US`, `SERVO_MAX_PULSE_US`: límites de pulso.
- `SERVO_PWM_FREQUENCY_HZ`: frecuencia de señal, 50 Hz por defecto.

El código usa el periférico MCPWM de ESP-IDF para no consumir los ocho canales LEDC que ya utiliza el control de los cuatro motores.

## Interfaz web

La pestaña Control incorpora:

- Dos deslizadores para las posiciones de servo.
- Botones de origen individual y conjunto.
- Tiempo X en milisegundos para la secuencia automática.
- Botón de ejecutar y cancelar secuencia.
- Selector de fuente: joystick web o mando USB.

Los mensajes WebSocket nuevos son `servo_set`, `servo_sequence`, `servo_home`, `servo_home_one` y `servo_cancel`. Todos requieren ser propietario del control. `stop` sigue disponible para cualquier cliente y cancela la secuencia.

## Mando PlayStation / USB

El mando se conecta al ordenador que ejecuta el navegador, no al ESP32. `frontend/gamepad.js` consulta la Gamepad API del navegador; `app.js` transforma las entradas y reutiliza `/ws/control`.

Mapeo estándar inicial:

| Entrada | Función |
|---|---|
| Stick izquierdo | Avance y giro del rover |
| Stick derecho | Ajuste incremental de servo 1 y servo 2 |
| Cruz (X) | Pedir o liberar control |
| Círculo | STOP |
| Cuadrado | Ambos servos a HOME |
| Triángulo | Ejecutar secuencia automática |

Se utiliza una zona muerta del 12 %. El mando debe ser reconocido por el sistema operativo y el navegador. Si el navegador informa un mapeo no estándar, habrá que adaptar los índices de ejes y botones de `gamepad.js`.

## LEDs: limitación de la versión recibida

La versión original del repositorio solo define `NUM_LEDS 1` en `firmware/src/main.cpp`, que corresponde al NeoPixel RGB de estado integrado en el ESP32-S3. No contiene controlador ni configuración de una cinta LED externa. No se ha reducido ese valor a cero porque apagaría el único indicador RGB del ESP32 y no modificaría una cinta que no está implementada en este código.

## Botón L1 — Efectos LED aleatorios

Una pulsación del botón L1 del mando PlayStation genera
un mensaje WebSocket:

{"type": "led_random"}

El backend comprueba que el cliente sea propietario
del control y envía al ESP32:

LED_RANDOM\n

El ESP32 ejecuta un efecto decorativo aleatorio
durante 6 segundos.

L1 puede utilizarse aunque la fuente de conducción
seleccionada sea el joystick web.

## Comportamiento seguro del Gamepad (PASO 4)

- `gamepad.js` solo acepta controladores con `mapping === "standard"`, al menos cuatro ejes y siete botones.
- Los botones de acción (X, círculo, cuadrado, triángulo, L1, R1 y R2) se notifican una vez por pulsación, no en cada lectura mientras se mantiene el botón.
- R1 sube y R2 baja la velocidad máxima un paso (5 %), entre 20 y 100 %.
- La primera lectura establece una línea base: conectar el mando con un botón ya presionado no ejecuta una acción automáticamente.
- L1 solicita un efecto LED aleatorio. Solo se acepta si el cliente tiene el control exclusivo, aunque la fuente de conducción seleccionada sea el joystick web.
- L2 (botón estándar 6) se lee como valor analógico `0..1`, con una zona muerta del 5 %. Se transmite como `boost` en los mensajes `move`; el backend decide su efecto y solo lo aplica al avance positivo.
- Tras STOP, cambio de fuente, adquisición de control, pérdida de foco o desconexión del mando, el frontend envía/neutraliza el movimiento y exige que las entradas activas vuelvan a neutro antes de reanudar.
- Si se desconecta el mando seleccionado, el frontend vuelve al joystick web y solicita STOP. No cambia silenciosamente a otro mando USB que ya estuviera conectado; espera un nuevo evento de conexión.

### Pruebas JavaScript

Con Node.js 18 o posterior, desde `rover/`:

```bash
node --check frontend/gamepad.js
node --check frontend/app.js
node --test tests/frontend/gamepad.test.cjs
```
