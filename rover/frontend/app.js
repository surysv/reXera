/* Lógica de la interfaz: WebSocket de control, estado y ajustes. */
(function () {
  "use strict";
  const $ = (id) => document.getElementById(id);

  // ====================================================
  // ESTADO GLOBAL
  // ====================================================
  const S = {

    ws: null,
    open: false,

    isOwner: false,
    ownerPresent: false,

    rate: 20,
    state: {},

    inputSource: "web",

    gamepadConnected: false,

    suspended: false,

    // Tras STOP, pérdida de foco o cambio de controlador,
    // exigir que los mandos vuelvan a neutro antes de reanudar.
    stopLatched: false,
    resumeBlocked: false,

    servoAngles: {
      1: 0,
      2: 0
    },

    // Inversión de ejes de conducción (se guarda en este navegador).
    invertX: localStorage.getItem("rover.invertX") === "1",
    invertY: localStorage.getItem("rover.invertY") === "1"
  };

  // ====================================================
  // PESTAÑAS
  // ====================================================
  /* ---------- pestañas ---------- */
  document.querySelectorAll(".tab").forEach((btn) =>
    btn.addEventListener("click", () => {
      document.querySelectorAll(".tab").forEach((b) => b.classList.toggle("active", b === btn));
      document.querySelectorAll(".tabpane").forEach((p) => p.classList.toggle("active", p.id === "tab-" + btn.dataset.tab));
      pollCamera();
      if (btn.dataset.tab === "status") refreshStatus();
      if (btn.dataset.tab === "settings") loadSettings();
    })
  );

  // ====================================================
  // WEBSOCKET
  // ====================================================
  /* ---------- WebSocket ---------- */
  function send(obj) {
    if (
      S.open &&
      S.ws &&
      S.ws.readyState === WebSocket.OPEN
    ) {
      S.ws.send(JSON.stringify(obj));
      return true;
    }

    return false;
  }

  function connect() {
    const proto = location.protocol === "https:" ? "wss" : "ws";
    const ws = new WebSocket(`${proto}://${location.host}/ws/control`);
    S.ws = ws;
    ws.onopen = () => { S.open = true; render(); };
    ws.onclose = () => {
      S.open = false;
      S.isOwner = false;
      S.ownerPresent = false;
      S.stopLatched = true;
      S.resumeBlocked = true;
      joy.setEnabled(false);
      updateBoostStatus(0);
      render();
      // El backend también libera al propietario y ordena parar al detectar
      // la desconexión. El navegador no reanuda el control automáticamente.
      setTimeout(connect, 1000);
    };

    ws.onmessage = (ev) => {
      let m;
      try {
        m = JSON.parse(ev.data);
      } catch (_) {
        flash("El servidor envió un mensaje no válido.");
        return;
      }

      if (m.type === "hello") {
        setRate(m.send_rate_hz);
      }
      else if (m.type === "state") {
        const wasOwner = S.isOwner;
        S.state = m;
        S.isOwner = m.is_owner;
        S.ownerPresent = m.owner_present;

        if (!wasOwner && S.isOwner) {
          // Tras adquirir el control, exigir sticks y gatillo en neutro.
          S.stopLatched = true;
          S.resumeBlocked = true;
        }

        if (wasOwner && !S.isOwner) {
          S.stopLatched = true;
          S.resumeBlocked = true;
          joy.reset();
          updateBoostStatus(0);
        }

        render();
      }
      else if (m.type === "denied") {
        flash(
          m.reason === "control_required"
            ? "Solicita el control para utilizar esta función."
            : "Otro cliente tiene el control ahora mismo."
        );
      }
      else if (m.type === "servo_accepted") {
        $("servo-msg").textContent = `Orden aceptada: ${m.command}.`;
      }
      else if (m.type === "led_accepted") {
        flash("Efecto LED decorativo aleatorio activado.");
      }
      else if (m.type === "stop_accepted") {
        flash("Parada transmitida al ESP32.");
      }
      else if (m.type === "move_error") {
        flash(m.detail || "No se pudo transmitir el movimiento.");
      }
      else if (m.type === "error") {
        flash(m.detail || "Error del servidor.");
      }
    };
  }
  
  // ====================================================
  // JOYSTICK WEB
  // ====================================================
  /* ---------- joystick y envío periódico ---------- */
  const joy = new Joystick($("pad"), $("knob"), (x, y) => {
    $("val-x").textContent = x;
    $("val-y").textContent = y;
    if (x === 0 && y === 0 && S.isOwner) send({ type: "move", x: 0, y: 0 }); // al soltar, sin esperar al tick
  });

  // ====================================================
  // GAMEPAD
  // ====================================================

  const gamepad = new GamepadController((status) => {
    const wasConnected = S.gamepadConnected;

    S.gamepadConnected = Boolean(
      status.connected && status.supported
    );

    $("gamepad-status").textContent = status.text;
    $("gamepad-status").classList.toggle(
      "bad",
      Boolean(status.connected && !status.supported)
    );

    const gamepadOption = $("input-source").querySelector(
      'option[value="gamepad"]'
    );
    if (gamepadOption) {
      gamepadOption.disabled = !S.gamepadConnected;
    }

    if (
      wasConnected &&
      !S.gamepadConnected &&
      S.inputSource === "gamepad"
    ) {
      S.inputSource = "web";
      $("input-source").value = "web";
      S.stopLatched = true;
      S.resumeBlocked = true;
      joy.reset();
      updateBoostStatus(0);
      send({ type: "stop" });
      flash("El mando se ha desconectado. Se ha solicitado STOP.");
    }

    render();
  });


  // ====================================================
  // CONFIGURACIÓN DE CONTROL
  // ====================================================

  let timer = null;

  let lastControlTick = performance.now();

  const SERVO_RATE_DEG_PER_SECOND = 65;

  const SERVO_LIMITS = {
    1: 120,
    2: 90
  };


  function updateBoostStatus(boost) {
    const element = $("boost-status");
    if (!element) return;

    const value = Number.isFinite(boost)
      ? Math.max(0, Math.min(1, boost))
      : 0;

    element.textContent = value > 0.005
      ? `AFTERBURNER L2: ${Math.round(value * 100)} %`
      : "AFTERBURNER L2: desactivado";

    element.classList.toggle("boost-active", value > 0.05);
  }

  function activeInputIsNeutral(gp, suspended) {
    if (suspended) return false;

    if (S.inputSource === "gamepad") {
      return Boolean(
        gp.connected &&
        gp.supported &&
        Math.abs(gp.x) <= 2 &&
        Math.abs(gp.y) <= 2 &&
        Math.abs(gp.servo1Axis) <= 0.05 &&
        Math.abs(gp.servo2Axis) <= 0.05 &&
        gp.boost <= 0.01
      );
    }

    return Math.abs(joy.x) <= 2 && Math.abs(joy.y) <= 2;
  }


  // ====================================================
  // ACTUALIZAR VISUALIZACIÓN DE SERVO
  // ====================================================

  function setServoDisplay(
    servo,
    angle
  ) {

    const bounded = Math.max(
      0,
      Math.min(
        SERVO_LIMITS[servo],
        Math.round(angle)
      )
    );

    S.servoAngles[servo] = bounded;

    $(`servo${servo}-angle`).value = bounded;

    $(`servo${servo}-value`).textContent = bounded;

    return bounded;
  }


  // ====================================================
  // ENVIAR ÁNGULO DE SERVO
  // ====================================================

  function sendServo(
    servo,
    angle
  ) {

    if (!S.isOwner) {
      return;
    }

    const bounded = setServoDisplay(
      servo,
      angle
    );

    send({
      type: "servo_set",
      servo,
      angle: bounded
    });
  }


  // ====================================================
  // BOTONES DEL MANDO
  // ====================================================

  function handleGamepadButtons(gp) {
    if (!gp.connected || !gp.supported) return;

    // X: solicitar o liberar control.
    if (gp.buttons.cross) {
      if (S.isOwner) {
        S.stopLatched = true;
        S.resumeBlocked = true;
        send({ type: "release_control" });
      } else {
        S.stopLatched = true;
        S.resumeBlocked = true;
        send({ type: "request_control" });
      }
    }

    // Círculo: parada desde cualquier cliente conectado.
    if (gp.buttons.circle) {
      S.stopLatched = true;
      joy.reset();
      updateBoostStatus(0);
      send({ type: "stop" });
    }

    if (!S.isOwner) return;

    // Triángulo: secuencia automática de servos.
    if (gp.buttons.triangle) {
      const wait = Number($("servo-sequence-wait").value);
      if (Number.isInteger(wait) && wait >= 0 && wait <= 60000) {
        send({ type: "servo_sequence", wait_ms: wait });
        $("servo-msg").textContent = "Secuencia automática solicitada desde el mando.";
      }
    }

    // R1 / R2: subir / bajar la velocidad máxima un paso del deslizador.
    if (gp.buttons.r1) stepMaxSpeed(+1);
    if (gp.buttons.r2) stepMaxSpeed(-1);

    // Cuadrado: ambos servos a origen.
    if (gp.buttons.square) {
      send({ type: "servo_home" });
      setServoDisplay(1, 0);
      setServoDisplay(2, 0);
    }
  }

// ====================================================
// RANDOM LED EFFECT BUTTON — L1
// ====================================================

function handleRandomLedButton(gp) {
  if (
    !gp.connected ||
    !gp.supported ||
    !gp.buttons.l1 ||
    !S.isOwner
  ) {
    return;
  }

  send({ type: "led_random" });
  flash("Solicitado un efecto LED decorativo aleatorio.");
}


  // ====================================================
  // CICLO PRINCIPAL DE CONTROL
  // ====================================================

  function setRate(hz) {
    const safeRate = Number.isFinite(Number(hz))
      ? Math.max(5, Math.min(50, Number(hz)))
      : 20;

    S.rate = safeRate;
    clearInterval(timer);
    lastControlTick = performance.now();

    timer = setInterval(() => {
      const now = performance.now();
      const dt = Math.max(0, Math.min(0.1, (now - lastControlTick) / 1000));
      lastControlTick = now;

      const gp = gamepad.poll();

      // L1 funciona también cuando se conduce con el joystick web.
      handleRandomLedButton(gp);

      // Las restantes acciones de botones requieren seleccionar el gamepad.
      if (S.inputSource === "gamepad") {
        handleGamepadButtons(gp);
      }

      if (!S.isOwner) {
        updateBoostStatus(0);
        return;
      }

      const suspended = S.suspended || document.hidden;
      let input = { x: 0, y: 0 };

      if (!suspended && S.inputSource === "gamepad" && gp.connected && gp.supported) {
        input = { x: gp.x, y: gp.y };
      } else if (!suspended && S.inputSource === "web") {
        input = { x: joy.x, y: joy.y };
      }

      if (S.invertX) input.x = -input.x || 0;
      if (S.invertY) input.y = -input.y || 0;

      let boost = (
        !suspended &&
        S.inputSource === "gamepad" &&
        gp.connected &&
        gp.supported
      ) ? gp.boost : 0;

      // Después de STOP, pérdida de foco, adquisición de control o cambio
      // de mando, mantener salida neutra hasta que todas las entradas activas
      // vuelvan al centro y L2 quede liberado.
      const controlBlocked = S.stopLatched || S.resumeBlocked;
      if (controlBlocked) {
        input = { x: 0, y: 0 };
        boost = 0;

        if (activeInputIsNeutral(gp, suspended)) {
          S.stopLatched = false;
          S.resumeBlocked = false;
        }
      }

      $("val-x").textContent = input.x;
      $("val-y").textContent = input.y;

      // Heartbeat continuo: 0,0 también mantiene vivo el control.
      send({
        type: "move",
        x: input.x,
        y: input.y,
        boost
      });

      updateBoostStatus(boost);

      // El stick derecho controla los servos solo cuando no hay una
      // parada enclavada y el mando está activo.
      if (
        !controlBlocked &&
        S.inputSource === "gamepad" &&
        gp.connected &&
        gp.supported &&
        !suspended
      ) {
        const next1 = S.servoAngles[1] +
          gp.servo1Axis * SERVO_RATE_DEG_PER_SECOND * dt;
        const next2 = S.servoAngles[2] +
          gp.servo2Axis * SERVO_RATE_DEG_PER_SECOND * dt;

        const rounded1 = Math.round(next1);
        const rounded2 = Math.round(next2);

        if (rounded1 !== S.servoAngles[1]) {
          sendServo(1, rounded1);
        }

        if (rounded2 !== S.servoAngles[2]) {
          sendServo(2, rounded2);
        }
      }
    }, 1000 / safeRate);
  }

  // ====================================================
  // BOTÓN STOP WEB
  // ====================================================
  $("btn-stop").addEventListener("click", () => {
    S.stopLatched = true;
    joy.reset();
    updateBoostStatus(0);
    send({ type: "stop" });
  });

  // ====================================================
  // PEDIR / LIBERAR CONTROL
  // ====================================================
  $("btn-control").addEventListener("click", () => {
    S.stopLatched = true;
    S.resumeBlocked = true;
    send({ type: S.isOwner ? "release_control" : "request_control" });
  });

  // ====================================================
  // CAMBIO DE FUENTE DE CONTROL
  // ====================================================
  $("input-source").addEventListener(
    "change",
    (event) => {

      S.inputSource = event.target.value;

      S.stopLatched = true;
      S.resumeBlocked = true;

      joy.reset();
      updateBoostStatus(0);

      send({
        type: "move",
        x: 0,
        y: 0,
        boost: 0
      });

      render();
    }
  );

  // ====================================================
  // INVERTIR CONTROLES
  // ====================================================
  [["invert-x", "invertX"], ["invert-y", "invertY"]].forEach(([id, key]) => {
    const box = $(id);
    box.checked = S[key];
    box.addEventListener("change", () => {
      S[key] = box.checked;
      localStorage.setItem("rover." + key, box.checked ? "1" : "0");
      // Igual que al cambiar de fuente: exigir neutro antes de reanudar.
      S.stopLatched = true;
      S.resumeBlocked = true;
      joy.reset();
      send({ type: "move", x: 0, y: 0, boost: 0 });
    });
  });

  // ====================================================
  // SLIDERS DE LOS SERVOS
  // ====================================================

  [1, 2].forEach(
    (servo) => {

      const slider = $(
        `servo${servo}-angle`
      );

      let debounce = null;


      // Mientras se arrastra el deslizador.
      slider.addEventListener(
        "input",
        () => {

          const angle = setServoDisplay(
            servo,
            Number(slider.value)
          );

          clearTimeout(debounce);

          debounce = setTimeout(
            () => sendServo(servo, angle),
            70
          );
        }
      );


      // Enviar la posición final.
      slider.addEventListener(
        "change",
        () => {

          clearTimeout(debounce);

          sendServo(
            servo,
            Number(slider.value)
          );
        }
      );


      // HOME individual.
      $(`servo${servo}-home`).addEventListener(
        "click",
        () => {

          send({
            type: "servo_home_one",
            servo
          });

          setServoDisplay(servo, 0);
        }
      );
    }
  );


  // ====================================================
  // SECUENCIA AUTOMÁTICA
  // ====================================================

  $("servo-sequence-start").addEventListener(
    "click",
    () => {

      const wait = Number(
        $("servo-sequence-wait").value
      );

      if (
        !Number.isInteger(wait) ||
        wait < 0 ||
        wait > 60000
      ) {

        $("servo-msg").textContent =
          "El tiempo debe ser un entero entre 0 y 60000 ms.";

        return;
      }

      send({
        type: "servo_sequence",
        wait_ms: wait
      });

      $("servo-msg").textContent =
        "Secuencia automática solicitada.";
    }
  );


  // ====================================================
  // HOME GENERAL
  // ====================================================

  $("servo-home-all").addEventListener(
    "click",
    () => {

      send({
        type: "servo_home"
      });

      setServoDisplay(1, 0);
      setServoDisplay(2, 0);
    }
  );


  // ====================================================
  // CANCELAR SECUENCIA
  // ====================================================

  $("servo-sequence-cancel").addEventListener(
    "click",
    () => {

      send({
        type: "servo_cancel"
      });
    }
  );

  // ====================================================
  // PÉRDIDA DE FOCO
  // ====================================================
  window.addEventListener(
    "blur",
    () => {

      S.suspended = true;
      S.stopLatched = true;
      S.resumeBlocked = true;

      joy.reset();
      updateBoostStatus(0);

      if (S.isOwner) {

        send({
          type: "stop"
        });
      }
    }
  );


  window.addEventListener(
    "focus",
    () => {

      S.suspended = false;
    }
  );


  document.addEventListener(
    "visibilitychange",
    () => {

      if (document.hidden) {

        S.suspended = true;
        S.stopLatched = true;
        S.resumeBlocked = true;

        joy.reset();
        updateBoostStatus(0);

        if (S.isOwner) {

          send({
            type: "stop"
          });
        }
      }

      else {

        S.suspended = false;
      }
    }
  );


  // ====================================================
  // VELOCIDAD MÁXIMA
  // ====================================================
  /* ---------- velocidad máxima ---------- */
  let speedTimer = null, speedDragging = false;
  $("speed").addEventListener("input", (e) => {
    speedDragging = true;
    $("speed-val").textContent = e.target.value;
    clearTimeout(speedTimer);
    speedTimer = setTimeout(async () => {
      await putConfig({ motion: { max_speed: Number(e.target.value) } });
      speedDragging = false;
    }, 200);
  });

  // Ajusta el deslizador un paso y reutiliza su envío con retardo.
  function stepMaxSpeed(direction) {
    const slider = $("speed");
    const step = Number(slider.step) || 5;
    const min = Number(slider.min);
    const max = Number(slider.max);
    const next = Math.max(min, Math.min(max, Number(slider.value) + direction * step));
    if (next === Number(slider.value)) return;
    slider.value = String(next);
    slider.dispatchEvent(new Event("input"));
  }

  // ====================================================
  // RENDERIZADO DE ESTADO
  // ====================================================
  /* ---------- renderizado ---------- */
  function render() {
    const wsPill = $("ws-pill");
    wsPill.className = "pill " + (S.open ? "ok" : "bad");
    wsPill.lastElementChild.textContent = S.open ? "Conectado" : "Desconectado";

    const ctl = $("ctl-pill");
    ctl.className = "pill " + (S.isOwner ? "ok" : S.ownerPresent ? "warn" : "");
    ctl.lastElementChild.textContent = S.isOwner ? "Tienes el control" : S.ownerPresent ? "Control ocupado" : "Control libre";

    const btn = $("btn-control");
    btn.textContent = S.isOwner ? "Liberar control" : "Pedir control";
    btn.disabled = !S.open || (!S.isOwner && S.ownerPresent);
    joy.setEnabled(
      S.open &&
      S.isOwner &&
      S.inputSource === "web"
    );

    $("input-source").disabled = !S.open;
    $("input-source").value = S.inputSource;

    const gamepadOption = $("input-source").querySelector(
      'option[value="gamepad"]'
    );
    if (gamepadOption) {
      gamepadOption.disabled = !S.gamepadConnected;
    }


    // Activar/desactivar controles de servos.
    const servoEnabled =
      S.open &&
      S.isOwner;


    [
      "servo1-angle",
      "servo2-angle",
      "servo1-home",
      "servo2-home",
      "servo-sequence-start",
      "servo-home-all",
      "servo-sequence-cancel"
    ].forEach(
      (id) => {

        $(id).disabled = !servoEnabled;
      }
    );
    
    if (S.state.max_speed !== undefined && !speedDragging) {
      $("speed").value = S.state.max_speed;
      $("speed-val").textContent = S.state.max_speed;
    }
    if (!S.isOwner && S.open) flash(S.ownerPresent ? "Otro cliente está conduciendo. Solo puedes ver." : "Pulsa «Pedir control» para conducir.");
    else if (S.isOwner) flash("");
  }

  // ====================================================
  // MENSAJES DE ESTADO
  // ====================================================
  let flashTimer = null;
  function flash(text) {
    $("msg").textContent = text;
    clearTimeout(flashTimer);
  }

  // ====================================================
  // CÁMARA
  // ====================================================
  /* ---------- vídeo ---------- */
  // El <img> solo está conectado al stream mientras se ve la pestaña Control: así el
  // backend no captura (ni gasta CPU) si nadie mira.
  const img = $("video-img"), vmsg = $("video-msg");
  const videoBox = $("video-box");
  const fullscreenButton = $("btn-video-fullscreen");
  let videoOn = false;

  fullscreenButton.addEventListener("click", async () => {
    try {
      if (document.fullscreenElement === videoBox) {
        await document.exitFullscreen();
      } else if (videoBox.requestFullscreen) {
        await videoBox.requestFullscreen();
      } else {
        flash("Este navegador no permite pantalla completa para la cámara.");
      }
    } catch (_) {
      flash("No se pudo abrir la cámara a pantalla completa.");
    }
  });

  document.addEventListener("fullscreenchange", () => {
    const active = document.fullscreenElement === videoBox;
    fullscreenButton.textContent = active ? "×" : "⛶";
    fullscreenButton.title = active
      ? "Salir de pantalla completa"
      : "Ver cámara a pantalla completa";
    fullscreenButton.setAttribute("aria-label", fullscreenButton.title);
  });
  const videoWanted = () => !document.hidden && $("tab-control").classList.contains("active");

  function stopVideo() { img.removeAttribute("src"); img.hidden = true; videoOn = false; }

  async function pollCamera() {
    let cam;
    try { cam = await (await fetch("/api/camera/status")).json(); } catch (e) { return; }
    if (videoOn && (cam.state === "disconnected" || cam.state === "error")) stopVideo(); // el stream murió
    if (cam.available && videoWanted() && !videoOn) {
      img.src = "/api/camera/stream?t=" + Date.now();
      img.hidden = false; videoOn = true;
    } else if (!videoWanted() && videoOn) {
      stopVideo();
    }
    vmsg.hidden = videoOn && cam.state === "streaming";
    if (!vmsg.hidden) {
      vmsg.querySelector("b").textContent = cam.available ? "Conectando con la cámara…" : "Webcam desconectada";
      $("video-detail").textContent = cam.detail || "";
    }
  }
  img.addEventListener("error", stopVideo);
  setInterval(pollCamera, 2000);
  document.addEventListener("visibilitychange", pollCamera);

  // ====================================================
  // ESTADO DEL SISTEMA
  // ====================================================
  /* ---------- estado del sistema ---------- */
  function stat(label, value, sub, level) {
    return `<div class="stat"><div class="label"><i class="dot ${level || ""}"></i>${label}</div>
      <div class="value">${value}</div>${sub ? `<div class="sub">${sub}</div>` : ""}</div>`;
  }
  const esc = (s) => String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));

  async function refreshStatus() {
    try {
      const d = await (await fetch("/api/status")).json();
      $("rover-name").textContent = d.rover + (d.demo ? " · DEMO" : "");
      const s = d.serial, c = d.camera, w = d.wifi, m = d.motion;
      $("status-grid").innerHTML = [
        stat("ESP32-S3", s.connected ? (s.simulated ? "Simulado" : "Conectado") : "Desconectado",
             s.connected ? `${s.frames_sent} tramas enviadas${s.last_rx ? " · ESP32: " + esc(s.last_rx) : ""}` : esc(s.error || "sin puerto"),
             s.connected ? (s.simulated ? "warn" : "ok") : "bad"),
        stat("Puerto serie", esc(s.port || "—"), `${s.baudrate} baud · protocolo ${esc(s.protocol)} · último: ${s.last_sent.x},${s.last_sent.y} · reconexiones: ${s.reconnects}`),
        stat("Webcam", c.state === "streaming" ? "Emitiendo" : c.available ? "Conectada" : "Desconectada",
             c.available ? `${esc(c.name)} · ${c.fps_measured} fps · ${c.clients} espectador(es)` : esc(c.detail || ""), c.available ? "ok" : "bad"),
        stat("Wi-Fi", esc(w.mode), esc(w.detail || w.ssid || ""), w.state === "not_implemented" ? "warn" : "ok"),
        stat("Dirección IP", esc(w.ip), `http://${esc(w.ip)}:${location.port || 80}`),
        stat("Clientes conectados", m.clients),
        stat("Control de movimiento", S.isOwner ? "Lo tienes tú" : S.ownerPresent ? "Ocupado" : "Libre",
             `Salida: ${m.output.x},${m.output.y} · avance ${m.max_speed}% · giro ${m.max_turn_speed ?? m.max_speed}% · watchdog: ${m.watchdog_trips} paros`,
             S.ownerPresent ? "warn" : "ok"),
      ].join("");
    } catch (e) {
      $("status-grid").innerHTML = stat("Backend", "Sin respuesta", esc(e.message), "bad");
    }
  }
  setInterval(() => { if ($("tab-status").classList.contains("active")) refreshStatus(); }, 2000);

  // ====================================================
  // CONFIGURACIÓN
  // ====================================================
  /* ---------- ajustes ---------- */
  async function putConfig(patch) {
    const r = await fetch("/api/config", { method: "PUT", headers: { "Content-Type": "application/json" }, body: JSON.stringify(patch) });
    return r.ok ? r.json() : Promise.reject(await r.json());
  }

  const fields = () => [...$("settings-form").querySelectorAll("[name]")];

  async function loadSettings() {
    const [cfg, st, ports] = await Promise.all([fetch("/api/config").then((r) => r.json()), fetch("/api/status").then((r) => r.json()),
                                               fetch("/api/serial/ports").then((r) => r.json())]);
    $("protocol-select").innerHTML = st.protocols.map((p) => `<option>${esc(p)}</option>`).join("");
    $("port-list").innerHTML = ["auto", ...ports.map((p) => p.device)].map((p) => `<option value="${esc(p)}">`).join("");
    const devs = st.camera.devices.map((d) => d.device);
    if (cfg.camera.device !== "auto" && !devs.includes(cfg.camera.device)) devs.push(cfg.camera.device);
    $("camera-select").innerHTML = ["auto", ...devs].map((d) => `<option>${esc(d)}</option>`).join("");
    for (const f of fields()) f.value = f.name.split(".").reduce((o, k) => o[k], cfg);
  }

  // ====================================================
  // GUARDAR CONFIGURACIÓN
  // ====================================================
  $("settings-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const patch = {};
    for (const f of fields()) {
      if (f.disabled) continue;
      const [sec, key] = f.name.split(".");
      (patch[sec] ||= {})[key] = f.type === "number" || f.name === "serial.baudrate" ? Number(f.value) : f.value;
    }
    try {
      await putConfig(patch);
      $("settings-msg").textContent = "Ajustes guardados.";
      refreshStatus();
    } catch (err) {
      $("settings-msg").textContent = "Error: " + (Array.isArray(err.detail) ? err.detail.map((d) => `${d.field}: ${d.msg}`).join("; ") : "no se pudo guardar");
    }
  });

  // ====================================================
  // INICIO
  // ====================================================
  /* ---------- inicio ---------- */
  render();
  connect();
  refreshStatus();
})();
