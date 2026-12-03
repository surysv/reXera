/*
 * Lectura de mandos USB mediante la Gamepad API.
 *
 * Mapeo estándar:
 *   Ejes 0/1: stick izquierdo (dirección/avance)
 *   Ejes 2/3: stick derecho (servos)
 *   Botones 0..5: X, círculo, cuadrado, triángulo, L1, R1
 *   Botón 6: L2 analógico (Afterburner)
 *   Botones 5/7: R1 sube / R2 baja la velocidad máxima
 *
 * Los botones de acción se notifican como flanco de pulsación:
 * solo true durante un ciclo al pasar de suelto a pulsado.
 */
(function (global) {
  "use strict";

  const AXIS_DEAD_ZONE = 0.05;
  const TRIGGER_DEAD_ZONE = 0.05;

  function clamp(value, min, max) {
    return Math.max(min, Math.min(max, value));
  }

  function normalizeAxis(value) {
    if (!Number.isFinite(value)) return 0;

    const v = clamp(value, -1, 1);
    const magnitude = Math.abs(v);

    if (magnitude <= AXIS_DEAD_ZONE) return 0;

    const scaled =
      (magnitude - AXIS_DEAD_ZONE) / (1 - AXIS_DEAD_ZONE);

    return Math.sign(v) * clamp(scaled, 0, 1);
  }

  function normalizeTrigger(button) {
    if (!button) return 0;

    // GamepadButton.value es analógico (0..1) en mandos estándar.
    // El fallback cubre implementaciones que solo exponen pressed.
    const raw = Number.isFinite(button.value)
      ? clamp(button.value, 0, 1)
      : (button.pressed ? 1 : 0);

    if (raw <= TRIGGER_DEAD_ZONE) return 0;

    return clamp(
      (raw - TRIGGER_DEAD_ZONE) / (1 - TRIGGER_DEAD_ZONE),
      0,
      1
    );
  }

  class GamepadController {
    constructor(onStatus) {
      this.onStatus = typeof onStatus === "function"
        ? onStatus
        : function () {};

      this.index = null;
      this.awaitingReconnect = false;
      this.prevButtons = [];
      this.buttonsInitialized = false;
      this.lastStatusKey = "";
      this.currentStatus = {
        connected: false,
        supported: false,
        text: "Conecta un mando USB para detectarlo."
      };

      this._onConnected = (event) => {
        if (!event || !event.gamepad) return;

        // No sustituir un mando activo por otro que se conecte después.
        // Solo seleccionar uno nuevo si no hay selección o esperábamos
        // la reconexión del mando anterior.
        if (this.index === null || this.awaitingReconnect) {
          this.index = event.gamepad.index;
          this.awaitingReconnect = false;
          this.prevButtons = [];
          this.buttonsInitialized = false;
          this._publishStatus(event.gamepad);
        }
      };

      this._onDisconnected = (event) => {
        if (!event || !event.gamepad) return;

        if (this.index === event.gamepad.index) {
          this.index = null;
          this.awaitingReconnect = true;
          this.prevButtons = [];
          this.buttonsInitialized = false;
          this._publishDisconnected("Mando desconectado");
        }
      };

      global.addEventListener("gamepadconnected", this._onConnected);
      global.addEventListener("gamepaddisconnected", this._onDisconnected);
    }

    _isSupported(gamepad) {
      return Boolean(
        gamepad &&
        gamepad.connected &&
        gamepad.mapping === "standard" &&
        gamepad.axes &&
        typeof gamepad.axes.length === "number" &&
        gamepad.axes.length >= 4 &&
        gamepad.buttons &&
        gamepad.buttons.length >= 7
      );
    }

    _publishStatus(gamepad) {
      const supported = this._isSupported(gamepad);
      const id = gamepad && gamepad.id
        ? gamepad.id
        : "Mando USB";

      const text = supported
        ? `${id} · mapeo estándar`
        : `${id} · mando conectado, pero necesita mapeo estándar, 4 ejes y 7 botones`;

      const key = `${supported}:${text}:${gamepad ? gamepad.index : "none"}`;

      this.currentStatus = {
        connected: Boolean(gamepad && gamepad.connected),
        supported,
        text,
        mapping: gamepad ? gamepad.mapping : ""
      };

      if (key !== this.lastStatusKey) {
        this.lastStatusKey = key;
        this.onStatus({ ...this.currentStatus });
      }

      return supported;
    }

    _publishDisconnected(text) {
      const key = `disconnected:${text}`;

      this.currentStatus = {
        connected: false,
        supported: false,
        text
      };

      if (key !== this.lastStatusKey) {
        this.lastStatusKey = key;
        this.onStatus({ ...this.currentStatus });
      }
    }

    _getGamepad() {
      if (
        typeof navigator === "undefined" ||
        typeof navigator.getGamepads !== "function"
      ) {
        this.index = null;
        this.prevButtons = [];
        this.buttonsInitialized = false;
        this._publishDisconnected("Este navegador no ofrece Gamepad API");
        return null;
      }

      let pads;
      try {
        pads = navigator.getGamepads();
      } catch (error) {
        this.index = null;
        this.prevButtons = [];
        this.buttonsInitialized = false;
        this._publishDisconnected("No se puede consultar el mando");
        return null;
      }

      if (!pads) pads = [];

      let gamepad = null;

      if (this.index !== null) {
        gamepad = pads[this.index];

        if (!gamepad || !gamepad.connected) {
          // No cambiar silenciosamente a un segundo mando ya conectado.
          // Esperar un nuevo evento gamepadconnected.
          this.index = null;
          this.awaitingReconnect = true;
          this.prevButtons = [];
          this.buttonsInitialized = false;
          this._publishDisconnected("Mando desconectado; conecta de nuevo el mando para reanudar.");
          return null;
        }
      } else if (!this.awaitingReconnect) {
        gamepad = Array.from(pads).find(
          (candidate) => candidate && candidate.connected
        ) || null;

        if (gamepad) {
          this.index = gamepad.index;
          this.prevButtons = [];
          this.buttonsInitialized = false;
        }
      }

      if (!gamepad) {
        this.prevButtons = [];
        this.buttonsInitialized = false;
        this._publishDisconnected(
          this.awaitingReconnect
            ? "Mando desconectado; conecta de nuevo el mando para reanudar."
            : "Conecta un mando USB para detectarlo."
        );
        return null;
      }

      this._publishStatus(gamepad);
      return gamepad;
    }

    poll() {
      const gamepad = this._getGamepad();

      if (!gamepad) {
        return this._neutral(false, false);
      }

      if (!this._isSupported(gamepad)) {
        this.prevButtons = [];
        this.buttonsInitialized = false;
        return this._neutral(true, false);
      }

      const currentButtons = Array.from(gamepad.buttons).map(
        (button) => Boolean(button && button.pressed)
      );

      // La primera lectura establece una línea base. Si el usuario conecta
      // el mando con un botón ya pulsado, no ejecutamos una acción por sorpresa.
      const hasPreviousState =
        this.buttonsInitialized &&
        this.prevButtons.length === currentButtons.length;

      const justPressed = (index) => Boolean(
        hasPreviousState &&
        currentButtons[index] &&
        !this.prevButtons[index]
      );

      const buttons = {
        cross: justPressed(0),
        circle: justPressed(1),
        square: justPressed(2),
        triangle: justPressed(3),
        l1: justPressed(4),
        r1: justPressed(5),
        r2: justPressed(7)
      };

      const boost = normalizeTrigger(gamepad.buttons[6]);

      this.prevButtons = currentButtons;
      this.buttonsInitialized = true;

      return {
        connected: true,
        supported: true,
        mapping: gamepad.mapping,

        // X = dirección (derecha positiva).
        x: Math.round(normalizeAxis(gamepad.axes[0]) * 100),

        // Y = avance (stick hacia delante positivo).
        y: Math.round(-normalizeAxis(gamepad.axes[1]) * 100),

        // Sticks derechos para servos.
        servo1Axis: normalizeAxis(gamepad.axes[2]),
        servo2Axis: -normalizeAxis(gamepad.axes[3]),

        // Presión analógica del gatillo L2, 0..1.
        boost,
        buttons
      };
    }

    _neutral(connected, supported) {
      return {
        connected,
        supported,
        mapping: "",
        x: 0,
        y: 0,
        servo1Axis: 0,
        servo2Axis: 0,
        boost: 0,
        buttons: {
          cross: false,
          circle: false,
          square: false,
          triangle: false,
          l1: false,
          r1: false,
          r2: false
        }
      };
    }

    dispose() {
      global.removeEventListener("gamepadconnected", this._onConnected);
      global.removeEventListener("gamepaddisconnected", this._onDisconnected);
      this.index = null;
      this.awaitingReconnect = false;
      this.prevButtons = [];
      this.buttonsInitialized = false;
    }
  }

  global.GamepadController = GamepadController;
  global.GamepadController.normalizeAxis = normalizeAxis;
  global.GamepadController.normalizeTrigger = normalizeTrigger;
})(window);
