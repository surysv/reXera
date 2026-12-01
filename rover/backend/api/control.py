"""WebSocket de control + estado + configuración.

Protocolo del WebSocket (JSON, un objeto por mensaje):

  cliente -> servidor
    {"type": "request_control"}          pedir el control de movimiento
    {"type": "release_control"}          liberarlo (envía 0,0)
    {"type": "move", "x": -100..100, "y": -100..100}   solo si eres el dueño
    {"type": "stop"}                     (0,0) inmediato; lo puede enviar cualquiera

  servidor -> cliente
    {"type": "hello", "id": "...", "send_rate_hz": 20}
    {"type": "state", "clients": n, "is_owner": bool, "owner_present": bool,
     "max_speed": 60, "output": {"x": 0, "y": 0}, "watchdog_trips": 0}
    {"type": "denied", "reason": "occupied"}
    {"type": "error", "detail": "..."}
"""
from __future__ import annotations

import asyncio
import json
import logging
import time
import uuid

from fastapi import APIRouter, Body, HTTPException, Request, WebSocket, WebSocketDisconnect
from pydantic import ValidationError

from ..config import merge_settings, save_settings
from ..controllers.serial_controller import PROTOCOLS, list_serial_ports

log = logging.getLogger(__name__)
router = APIRouter()

# ======================================================
# HUB DE CLIENTES WEBSOCKET
# ======================================================
class Hub:
    """Conexiones WebSocket abiertas y difusión del estado."""

    def __init__(self, motion):
        self.motion = motion
        self.conns: dict[str, WebSocket] = {}
        self._tasks: set[asyncio.Task] = set()

    async def broadcast(self) -> None:
        for cid, ws in list(self.conns.items()):
            try:
                await ws.send_json({"type": "state", **self.motion.snapshot(cid)})
            except Exception:  # cliente caído: su handler limpiará
                pass

    def schedule_broadcast(self) -> None:
        try:
            task = asyncio.get_running_loop().create_task(self.broadcast())
        except RuntimeError:  # sin bucle (tests síncronos)
            return
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)

# ======================================================
# WEBSOCKET DE CONTROL
# ======================================================
@router.websocket("/ws/control")
async def ws_control(ws: WebSocket) -> None:
    await ws.accept()
    st = ws.app.state
    motion, hub = st.motion, st.hub
    cid = uuid.uuid4().hex[:8]
    hub.conns[cid] = ws
    await ws.send_json({"type": "hello", "id": cid, "send_rate_hz": st.settings.motion.send_rate_hz})
    motion.connect(cid)
    try:
        while True:
            raw = await ws.receive_text()
            try:
                msg = json.loads(raw)
                kind = msg["type"]
            except (ValueError, KeyError, TypeError):
                await ws.send_json({"type": "error", "detail": "mensaje JSON inválido"})
                continue

            # ------------------------------------------
            # MOVIMIENTO
            # ------------------------------------------
            if kind == "move":

              motion.move(
                  cid,
                  msg.get("x"),
                  msg.get("y"),
                  msg.get("boost", 0.0)
            )
              
            # ------------------------------------------
            # STOP
            # ------------------------------------------
            elif kind == "stop":
                motion.stop(cid)

            # ------------------------------------------
            # PEDIR CONTROL
            # ------------------------------------------
            elif kind == "request_control":
                if not motion.request_control(cid):
                    await ws.send_json({"type": "denied", "reason": "occupied"})

            # ------------------------------------------
            # LIBERAR CONTROL
            # ------------------------------------------
            elif kind == "release_control":
                motion.release_control(cid)

          
            # ------------------------------------------
            # CONTROL DE SERVOS
            # ------------------------------------------

            elif kind in {
                "servo_set",
                "servo_sequence",
                "servo_home",
                "servo_home_one",
                "servo_cancel",
                "led_random"
            }:

                # Requiere propietario del control.
                if cid != motion.owner:

                    await ws.send_json({
                        "type": "denied",
                        "reason": "control_required"
                    })

                    continue

                try:

                    # SERVO INDIVIDUAL
                    if kind == "servo_set":

                        servo = msg.get("servo")
                        angle = msg.get("angle")

                        sent = st.serial.set_servo(
                            servo,
                            angle
                        )

                        detail = {
                            "servo": servo,
                            "angle": angle
                        }


                    # SECUENCIA AUTOMÁTICA
                    elif kind == "servo_sequence":

                        wait_ms = msg.get(
                            "wait_ms",
                            1000
                        )

                        sent = st.serial.start_servo_sequence(
                            wait_ms
                        )

                        detail = {
                            "wait_ms": wait_ms
                        }


                    # HOME GENERAL
                    elif kind == "servo_home":

                        sent = st.serial.home_servos()

                        detail = {}


                    # HOME INDIVIDUAL
                    elif kind == "servo_home_one":

                        servo = msg.get("servo")

                        sent = st.serial.home_servo(
                            servo
                        )

                        detail = {
                            "servo": servo
                        }


                    # CANCELAR
                    else:

                       elif kind == "servo_cancel":

                        sent = st.serial.cancel_servo_sequence()

                         detail = {}

                        else:

                          # Efecto LED aleatorio.
                          sent = st.serial.trigger_random_led_effect()

                          detail = {}

                except (
                    TypeError,
                    ValueError
                ) as exc:

                    await ws.send_json({
                        "type": "error",
                        "detail": str(exc)
                    })

                    continue


                # ----------------------------------
                # RESPUESTA
                # ----------------------------------

                if not sent:

                    await ws.send_json({
                        "type": "error",
                        "detail": (
                            st.serial.last_error
                            or "no se pudo enviar la orden al ESP32"
                        )
                    })

                else:

                    response_type = (
                    "led_accepted"
                    if kind == "led_random"
                    else "servo_accepted"
                    )

                  await ws.send_json({
                  "type": response_type,
                  "command": kind,
                  **detail
                  })


            # ------------------------------------------
            # MENSAJE DESCONOCIDO
            # ------------------------------------------
            else:
                await ws.send_json({"type": "error", "detail": f"tipo desconocido: {kind!r}"})
    except WebSocketDisconnect:
        pass
    finally:
        hub.conns.pop(cid, None)
        motion.disconnect(cid)  # si era el dueño: (0,0)

# ======================================================
# ESTADO
# ======================================================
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

# ======================================================
# PUERTOS SERIE
# ======================================================
@router.get("/api/serial/ports")
def serial_ports() -> list[dict]:
    return list_serial_ports()

# ======================================================
# CONFIGURACIÓN
# ======================================================
@router.get("/api/config")
def get_config(request: Request) -> dict:
    return request.app.state.settings.model_dump()


@router.put("/api/config")
async def put_config(request: Request, patch: dict = Body(...)) -> dict:
    """Cambio parcial, p. ej. {"motion": {"max_speed": 40}}. Valida todo antes de aplicar."""
    st = request.app.state
    try:
        new = merge_settings(st.settings, patch)
    except ValidationError as exc:
        detail = [{"field": ".".join(map(str, e["loc"])), "msg": e["msg"]} for e in exc.errors()]
        raise HTTPException(status_code=422, detail=detail) from None
    if new.serial.protocol not in PROTOCOLS:
        raise HTTPException(422, detail=[{"field": "serial.protocol", "msg": "protocolo desconocido"}])

    cam_changed = new.camera != st.settings.camera
    st.settings = new
    st.motion.set_max_speed(new.motion.max_speed)
    st.motion.set_max_turn_speed(new.motion.max_turn_speed)
    st.motion.watchdog_s = new.motion.watchdog_ms / 1000
    st.motion.control_timeout_s = new.motion.control_timeout_s
    st.serial.reconfigure(new.serial.port, new.serial.baudrate, new.serial.protocol)
    save_settings(new, st.config_path)
    if cam_changed:
        await st.camera.restart()
    return new.model_dump()
