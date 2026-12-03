"""WebSocket de control y endpoints REST de estado/configuración.

Mensajes cliente -> servidor:
    {"type": "request_control"}
    {"type": "release_control"}
    {"type": "move", "x": -100..100, "y": -100..100, "boost": 0..1}
    {"type": "stop"}
    {"type": "servo_set", "servo": 1|2, "angle": int}
    {"type": "servo_sequence", "wait_ms": int}
    {"type": "servo_home"}
    {"type": "servo_home_one", "servo": 1|2}
    {"type": "servo_cancel"}
    {"type": "led_random"}

Mensajes servidor -> cliente:
    hello, state, denied, error, servo_accepted, led_accepted,
    move_error y stop_accepted.

La conducción, los servos y los efectos decorativos requieren el control
exclusivo. STOP puede enviarlo cualquier cliente conectado.
"""
from __future__ import annotations

import asyncio
import json
import logging
import time
import uuid
from typing import Any

from fastapi import APIRouter, Body, HTTPException, Request, WebSocket, WebSocketDisconnect
from pydantic import ValidationError

from ..config import merge_settings, save_settings
from ..controllers.serial_controller import PROTOCOLS, list_serial_ports
from ..motion import sanitize_boost, sanitize_xy

log = logging.getLogger(__name__)
router = APIRouter()


class Hub:
    """Gestiona clientes y difunde el estado sin acumular tareas de broadcast."""

    def __init__(self, motion: Any) -> None:
        self.motion = motion
        self.conns: dict[str, WebSocket] = {}
        self._broadcast_pending = False
        self._tasks: set[asyncio.Task] = set()

    async def broadcast(self) -> None:
        # Enviar secuencialmente a cada cliente; un cliente desconectado no
        # debe impedir que los demás reciban el estado.
        for cid, ws in list(self.conns.items()):
            try:
                await ws.send_json({"type": "state", **self.motion.snapshot(cid)})
            except (RuntimeError, WebSocketDisconnect, OSError):
                # El handler del cliente se encargará de limpiar la conexión.
                continue
            except Exception:
                log.debug("No se pudo difundir estado a %s", cid, exc_info=True)

    async def _broadcast_once(self) -> None:
        try:
            # Agrupar varios cambios producidos en el mismo ciclo del event loop.
            await asyncio.sleep(0)
            await self.broadcast()
        finally:
            self._broadcast_pending = False

    def schedule_broadcast(self) -> None:
        try:
            loop = asyncio.get_running_loop()
        except RuntimeError:
            # Puede ocurrir en pruebas unitarias síncronas.
            return

        if self._broadcast_pending:
            return

        self._broadcast_pending = True
        task = loop.create_task(self._broadcast_once())
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)


async def _send_error(ws: WebSocket, detail: str) -> None:
    await ws.send_json({"type": "error", "detail": detail})


async def _handle_actuator_command(
    ws: WebSocket,
    st: Any,
    kind: str,
    msg: dict[str, Any],
) -> None:
    """Valida y envía una orden no relacionada con el movimiento."""
    serial = st.serial

    try:
        if kind == "servo_set":
            servo = msg.get("servo")
            angle = msg.get("angle")
            sent = serial.set_servo(servo, angle)
            detail = {"servo": servo, "angle": angle}

        elif kind == "servo_sequence":
            wait_ms = msg.get("wait_ms", 1000)
            sent = serial.start_servo_sequence(wait_ms)
            detail = {"wait_ms": wait_ms}

        elif kind == "servo_home":
            sent = serial.home_servos()
            detail = {}

        elif kind == "servo_home_one":
            servo = msg.get("servo")
            sent = serial.home_servo(servo)
            detail = {"servo": servo}

        elif kind == "servo_cancel":
            sent = serial.cancel_servo_sequence()
            detail = {}

        elif kind == "led_random":
            sent = serial.trigger_random_led_effect()
            detail = {}

        else:  # Defensa adicional: el router solo llama con tipos conocidos.
            await _send_error(ws, f"comando de actuador desconocido: {kind!r}")
            return

    except (TypeError, ValueError) as exc:
        await _send_error(ws, str(exc))
        return

    if not sent:
        await _send_error(
            ws,
            serial.last_error or "no se pudo transmitir la orden al ESP32",
        )
        return

    response_type = "led_accepted" if kind == "led_random" else "servo_accepted"
    await ws.send_json({"type": response_type, "command": kind, **detail})


@router.websocket("/ws/control")
async def ws_control(ws: WebSocket) -> None:
    await ws.accept()

    st = ws.app.state
    motion = st.motion
    hub = st.hub
    cid = uuid.uuid4().hex[:8]
    registered = False
    move_error_reported = False

    try:
        hub.conns[cid] = ws
        motion.connect(cid)
        registered = True

        await ws.send_json({
            "type": "hello",
            "id": cid,
            "send_rate_hz": st.settings.motion.send_rate_hz,
        })

        while True:
            raw = await ws.receive_text()

            try:
                msg = json.loads(raw)
            except (json.JSONDecodeError, TypeError, ValueError):
                await _send_error(ws, "mensaje JSON inválido")
                continue

            if not isinstance(msg, dict):
                await _send_error(ws, "el mensaje debe ser un objeto JSON")
                continue

            kind = msg.get("type")
            if not isinstance(kind, str) or not kind:
                await _send_error(ws, "falta un campo 'type' válido")
                continue

            # ----------------------------------------------------------
            # MOVIMIENTO: propietario exclusivo y heartbeat continuo.
            # ----------------------------------------------------------
            if kind == "move":
                if cid != motion.owner:
                    await ws.send_json({
                        "type": "denied",
                        "reason": "control_required",
                    })
                    continue

                # Validar aquí para devolver errores de entrada concretos.
                # MotionManager vuelve a validar antes de aplicar la orden.
                try:
                    x, y = sanitize_xy(msg.get("x"), msg.get("y"))
                    boost = sanitize_boost(msg.get("boost", 0.0))
                except ValueError as exc:
                    await _send_error(ws, str(exc))
                    continue

                sent = motion.move(cid, x, y, boost)

                # No mandar un error en cada tick (40 Hz) si se pierde el
                # USB. Se informa una vez y se limpia el aviso al recuperar.
                if not sent:
                    detail = (
                        st.serial.last_error
                        or "orden de movimiento no transmitida"
                    )
                    # Parar y revocar el propietario.
                    motion.stop(cid)
                    if not move_error_reported:
                        await ws.send_json({
                            "type": "move_error",
                            "detail": detail,
                        })
                    move_error_reported = True
                else:
                    move_error_reported = False

            # ----------------------------------------------------------
            # STOP: disponible a cualquier cliente conectado.
            # ----------------------------------------------------------
            elif kind == "stop":
                stopped = motion.stop(cid)
                if stopped:
                    await ws.send_json({"type": "stop_accepted"})
                else:
                    await _send_error(
                        ws,
                        st.serial.last_error
                        or "no se pudo transmitir STOP al ESP32",
                    )

            # ----------------------------------------------------------
            # SOLICITAR CONTROL.
            # ----------------------------------------------------------
            elif kind == "request_control":
                if not motion.request_control(cid):
                    await ws.send_json({
                        "type": "denied",
                        "reason": "occupied",
                    })

            # ----------------------------------------------------------
            # LIBERAR CONTROL.
            # ----------------------------------------------------------
            elif kind == "release_control":
                if not motion.release_control(cid):
                    await ws.send_json({
                        "type": "denied",
                        "reason": "not_owner",
                    })

            # ----------------------------------------------------------
            # SERVOS Y LEDS: requieren ser propietario.
            # ----------------------------------------------------------
            elif kind in {
                "servo_set",
                "servo_sequence",
                "servo_home",
                "servo_home_one",
                "servo_cancel",
                "led_random",
            }:
                if cid != motion.owner:
                    await ws.send_json({
                        "type": "denied",
                        "reason": "control_required",
                    })
                    continue

                await _handle_actuator_command(ws, st, kind, msg)

            # ----------------------------------------------------------
            # MENSAJES DESCONOCIDOS.
            # ----------------------------------------------------------
            else:
                await _send_error(ws, f"tipo desconocido: {kind!r}")

    except WebSocketDisconnect:
        pass
    except Exception:
        log.exception("Error inesperado en WebSocket de control (%s)", cid)
        try:
            await ws.close(code=1011, reason="internal control error")
        except Exception:
            pass
    finally:
        hub.conns.pop(cid, None)
        if registered:
            # Si era el propietario, MotionManager detiene y libera el rover.
            motion.disconnect(cid)


# ---------------------------------------------------------------------------
# REST: estado
# ---------------------------------------------------------------------------
@router.get("/api/status")
def status(request: Request) -> dict:
    st = request.app.state
    return {
        "rover": st.settings.rover.name,
        "demo": st.settings.demo,
        "uptime_s": round(time.monotonic() - st.started, 1),
        "serial": st.serial.status(),
        "camera": st.camera.status(),
        "wifi": st.wifi.status(),
        "motion": st.motion.snapshot(),
        "protocols": sorted(PROTOCOLS),
    }


# ---------------------------------------------------------------------------
# REST: puertos serie
# ---------------------------------------------------------------------------
@router.get("/api/serial/ports")
def serial_ports() -> list[dict]:
    return list_serial_ports()


# ---------------------------------------------------------------------------
# REST: configuración
# ---------------------------------------------------------------------------
@router.get("/api/config")
def get_config(request: Request) -> dict:
    return request.app.state.settings.model_dump()


@router.put("/api/config")
async def put_config(request: Request, patch: dict = Body(...)) -> dict:
    """Aplica un parche parcial, valida y persiste la configuración."""
    st = request.app.state

    if not isinstance(patch, dict):
        raise HTTPException(status_code=422, detail="el cuerpo debe ser un objeto JSON")

    try:
        new = merge_settings(st.settings, patch)
    except ValidationError as exc:
        detail = [
            {
                "field": ".".join(map(str, error["loc"])),
                "msg": error["msg"],
            }
            for error in exc.errors()
        ]
        raise HTTPException(status_code=422, detail=detail) from None

    if new.serial.protocol not in PROTOCOLS:
        raise HTTPException(
            status_code=422,
            detail=[{
                "field": "serial.protocol",
                "msg": "protocolo desconocido",
            }],
        )

    camera_changed = new.camera != st.settings.camera

    # Reconfigurar el controlador antes de publicar la nueva configuración.
    try:
        st.serial.reconfigure(
            new.serial.port,
            new.serial.baudrate,
            new.serial.protocol,
        )
    except (TypeError, ValueError) as exc:
        raise HTTPException(status_code=422, detail=str(exc)) from None

    st.motion.set_max_speed(new.motion.max_speed)
    st.motion.set_max_turn_speed(new.motion.max_turn_speed)
    st.motion.watchdog_s = new.motion.watchdog_ms / 1000.0
    st.motion.control_timeout_s = new.motion.control_timeout_s

    st.settings = new
    save_settings(new, st.config_path)

    if camera_changed:
        await st.camera.restart()

    return new.model_dump()
