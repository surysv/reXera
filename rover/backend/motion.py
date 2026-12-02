
"""Control de movimiento XERA: velocidad, giro, afterburner y watchdog."""

from __future__ import annotations

import logging
import math
import time
from typing import Callable

from .controllers.serial_controller import LIMIT, SerialController

log = logging.getLogger(__name__)


def sanitize_xy(x: object, y: object) -> tuple[int, int]:
    out = []

    for name, value in (("x", x), ("y", y)):
        if (
            isinstance(value, bool)
            or not isinstance(value, (int, float))
            or not math.isfinite(value)
        ):
            raise ValueError(f"{name} inválido: {value!r}")

        out.append(
            max(-LIMIT, min(LIMIT, int(round(value))))
        )

    return out[0], out[1]


def sanitize_boost(boost: object) -> float:
    """Valida la presión analógica de L2: 0.0 a 1.0."""

    if (
        isinstance(boost, bool)
        or not isinstance(boost, (int, float))
        or not math.isfinite(boost)
    ):
        raise ValueError("boost debe ser numérico")

    if not 0.0 <= float(boost) <= 1.0:
        raise ValueError("boost debe estar entre 0 y 1")

    return float(boost)


def scale_speed(
    x: int,
    y: int,
    max_speed: int,
    max_turn_speed: int | None = None,
    boost: float = 0.0,
) -> tuple[int, int]:
    """
    Devuelve (steering, throttle).

    La velocidad lineal normal utiliza max_speed.
    La dirección utiliza max_turn_speed.
    L2 aumenta progresivamente solo el avance positivo.
    """

    turn_limit = (
        max_speed
        if max_turn_speed is None
        else max_turn_speed
    )

    linear_limit = max_speed

    # Afterburner exclusivamente hacia delante.
    if y > 0 and boost > 0:
        linear_limit = (
            max_speed
            + (100 - max_speed) * boost
        )

    steering = int(round(
        x * turn_limit / 100
    ))

    throttle = int(round(
        y * linear_limit / 100
    ))

    return steering, throttle


class MotionManager:

    def __init__(
        self,
        serial: SerialController,
        max_speed: int = 60,
        max_turn_speed: int | None = None,
        watchdog_s: float = 0.3,
        control_timeout_s: float = 5.0,
        clock: Callable[[], float] = time.monotonic,
    ):

        self.serial = serial

        self.max_speed = max_speed

        self.max_turn_speed = max_turn_speed

        self.watchdog_s = watchdog_s

        self.control_timeout_s = control_timeout_s

        self.clock = clock

        self.clients: set[str] = set()

        self.owner: str | None = None

        self.output: tuple[int, int] = (0, 0)

        self.watchdog_trips = 0

        self._last_cmd = 0.0

        self._owner_seen = 0.0

        self._watchdog_tripped = False

        self.boost_factor = 0.0

        self.on_change: Callable[[], None] | None = None

    # ==================================================
    # UTILIDADES
    # ==================================================

    def _changed(self):
        if self.on_change:
            self.on_change()

    def _apply(self, x: int, y: int) -> bool:

        try:
            sent = self.serial.send(x, y)

        except ValueError:
            log.exception("Orden de movimiento inválida")
            return False

        if not sent:
            return False

        self.output = (x, y)

        return True

    def cancel_servo_sequence(self):

        cancel = getattr(
            self.serial,
            "cancel_servo_sequence",
            None
        )

        if callable(cancel):
            cancel()

    def emergency_stop(self) -> bool:
        # Utilizar la orden STOP dedicada del controlador serie.
        stop = getattr(self.serial, "stop", None)

        try:
            if callable(stop):
                sent = bool(stop())
            else:
                sent = self._apply(0, 0)

        except Exception:
            log.exception(
                "No se pudo transmitir STOP al ESP32"
            )
            sent = False

        if sent:
            self.output = (0, 0)

        self.boost_factor = 0.0

        return sent

    # ==================================================
    # CLIENTES
    # ==================================================

    def connect(self, cid: str):

        self.clients.add(cid)

        self._changed()

    def disconnect(self, cid: str):

        self.clients.discard(cid)

        if cid == self.owner:

            self.owner = None

            self.emergency_stop()

            self.cancel_servo_sequence()

        self._changed()

    # ==================================================
    # CONTROL EXCLUSIVO
    # ==================================================

    def request_control(self, cid: str) -> bool:

        if cid not in self.clients:
            return False

        if self.owner not in (None, cid):
            return False

        if self.owner is None:

            self.owner = cid

            self._owner_seen = self._last_cmd = self.clock()

            self._watchdog_tripped = False

            self._changed()

        return True

    def release_control(self, cid: str) -> bool:

        if cid != self.owner:
            return False

        self.owner = None

        self.emergency_stop()

        self.cancel_servo_sequence()

        self._changed()

        return True

    # ==================================================
    # MOVIMIENTO Y AFTERBURNER
    # ==================================================

    def move(
        self,
        cid: str,
        x: object,
        y: object,
        boost: object = 0.0
    ) -> bool:

        if cid != self.owner:
            return False

        try:

            xi, yi = sanitize_xy(x, y)

            boost_value = sanitize_boost(boost)

        except ValueError:
            return False

        out = scale_speed(
            xi,
            yi,
            self.max_speed,
            self.max_turn_speed,
            boost_value
        )

        sent = self._apply(*out)

        if not sent:
            return False

        now = self.clock()

        self._owner_seen = now
        self._last_cmd = now

        self._watchdog_tripped = False

        # Mostrar boost solamente cuando hay avance positivo.
        self.boost_factor = (
            boost_value
            if yi > 0
            else 0.0
        )

        self._changed()

        return True

        # ==================================================
    # STOP
    # ==================================================

    def stop(self, cid: str | None = None) -> bool:
        """
        Parada global enclavada.

        STOP puede solicitarlo cualquier cliente.
        Se detienen los motores, se cancelan los servos
        y se revoca el control del propietario actual.
        """

        sent = self.emergency_stop()

        self.cancel_servo_sequence()

        # Revocar al propietario.
        self.owner = None

        self._last_cmd = self.clock()
        self._owner_seen = self._last_cmd

        self._watchdog_tripped = False

        self._changed()

        return sent

    # ==================================================
    # CONFIGURACIÓN
    # ==================================================

    def set_max_speed(self, value: int):

        self.max_speed = value

        self._changed()

    def set_max_turn_speed(self, value: int):

        self.max_turn_speed = value

        self._changed()

    # ==================================================
    # WATCHDOG
    # ==================================================

    def check(self):

        now = self.clock()

        if self.owner is None:
            return

        sequence_active = bool(
            getattr(
                self.serial,
                "servo_sequence_active",
                False
            )
        )

        if (
            (
                self.output != (0, 0)
                or sequence_active
            )
            and not self._watchdog_tripped
            and now - self._last_cmd > self.watchdog_s
        ):

            self.watchdog_trips += 1

            log.warning(
                "Watchdog: pérdida de órdenes. STOP."
            )

            self.emergency_stop()

            self.cancel_servo_sequence()

            self._watchdog_tripped = True

            self._changed()

        if (
            now - self._owner_seen
            > self.control_timeout_s
        ):

            self.owner = None

            self.emergency_stop()

            self.cancel_servo_sequence()

            # Revocar el propietario para impedir que una pestaña
# bloqueada reactive el movimiento con heartbeats antiguos.

            self.owner = None

            self._watchdog_tripped = True

            self._changed()

    # ==================================================
    # ESTADO
    # ==================================================

    def snapshot(self, cid: str | None = None) -> dict:

        return {

            "clients": len(self.clients),

            "owner_present": self.owner is not None,

            "is_owner": (
                cid is not None
                and cid == self.owner
            ),

            "max_speed": self.max_speed,

            "max_turn_speed": (
                self.max_speed
                if self.max_turn_speed is None
                else self.max_turn_speed
            ),

            "boost_active": self.boost_factor > 0.05,

            "boost_factor": round(
                self.boost_factor,
                2
            ),

            "output": {
                "x": self.output[0],
                "y": self.output[1]
            },

            "watchdog_trips": self.watchdog_trips
        }
