"""Comunicación con el ESP32-S3 por UART/USB.

Capas:
1. UartProtocol: codifica y decodifica el movimiento (x=steering, y=throttle).
2. Transport: comunicación física (PySerialTransport) o simulada (SimulatedTransport).
3. SerialController: valida, envía órdenes, gestiona reconexión y recoge respuestas.

El protocolo de movimiento CSV se mantiene compatible con el firmware original:
    throttle,steering\n
Las órdenes auxiliares (servos, STOP y LEDs) son líneas de texto independientes.
"""
from __future__ import annotations

import logging
import math
import os
import re
import threading
import time
from abc import ABC, abstractmethod
from collections import deque
from typing import Callable

log = logging.getLogger(__name__)

LIMIT = 100
SERVO_LIMITS: dict[int, int] = {1: 120, 2: 90}
SERVO_HOME_ANGLES: dict[int, int] = {1: 0, 2: 0}
MAX_SERVO_SEQUENCE_WAIT_MS = 60_000


# ---------------------------------------------------------------------------
# Validación de movimiento
# ---------------------------------------------------------------------------
def validate_xy(x: object, y: object) -> tuple[int, int]:
    """Valida y devuelve (x=steering, y=throttle) como enteros."""
    out: list[int] = []
    for name, value in (("x", x), ("y", y)):
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise ValueError(f"{name} debe ser numérico, recibido {value!r}")
        if isinstance(value, float) and not math.isfinite(value):
            raise ValueError(f"{name} no es un número finito: {value!r}")
        integer = int(round(value))
        if not -LIMIT <= integer <= LIMIT:
            raise ValueError(f"{name}={integer} fuera de rango [-{LIMIT}, {LIMIT}]")
        out.append(integer)
    return out[0], out[1]


# ---------------------------------------------------------------------------
# Protocolos
# ---------------------------------------------------------------------------
class UartProtocol(ABC):
    """Convierte movimiento (x=steering, y=throttle) a bytes y viceversa."""

    name: str = "base"

    @abstractmethod
    def encode(self, x: int, y: int) -> bytes:
        raise NotImplementedError

    @abstractmethod
    def decode(self, frame: bytes) -> tuple[int, int]:
        raise NotImplementedError


class CsvProtocol(UartProtocol):
    """Firmware XERA: throttle,steering\n (orden de cable invertido respecto a x,y)."""

    name = "csv"

    def encode(self, x: int, y: int) -> bytes:
        return f"{y},{x}\n".encode("ascii")

    def decode(self, frame: bytes) -> tuple[int, int]:
        try:
            text = frame.decode("ascii").strip()
            parts = text.split(",")
            if len(parts) != 2:
                raise ValueError("se esperan exactamente dos campos")
            throttle_text, steering_text = parts
            # int() permite espacios periféricos, como el parser del firmware.
            throttle = int(throttle_text.strip(), 10)
            steering = int(steering_text.strip(), 10)
            return validate_xy(steering, throttle)
        except (UnicodeDecodeError, ValueError) as exc:
            raise ValueError(f"trama CSV inválida {frame!r}: {exc}") from exc


PROTOCOLS: dict[str, type[UartProtocol]] = {CsvProtocol.name: CsvProtocol}


def register_protocol(cls: type[UartProtocol]) -> type[UartProtocol]:
    PROTOCOLS[cls.name] = cls
    return cls


def get_protocol(name: str) -> UartProtocol:
    try:
        return PROTOCOLS[name]()
    except KeyError:
        raise ValueError(
            f"protocolo desconocido {name!r}; disponibles: {sorted(PROTOCOLS)}"
        ) from None


# ---------------------------------------------------------------------------
# Transportes
# ---------------------------------------------------------------------------
class Transport(ABC):
    port: str = ""
    baudrate: int = 0

    def read_available(self) -> bytes:
        return b""

    @abstractmethod
    def open(self) -> None:
        raise NotImplementedError

    @abstractmethod
    def close(self) -> None:
        raise NotImplementedError

    @abstractmethod
    def write(self, data: bytes) -> None:
        """Escribe una trama; lanza OSError si falla."""
        raise NotImplementedError

    @property
    @abstractmethod
    def is_open(self) -> bool:
        raise NotImplementedError


# ---------------------------------------------------------------------------
# Transporte simulado
# ---------------------------------------------------------------------------
class SimulatedTransport(Transport):
    """ESP32 virtual con validación de comandos y simulación temporal de servos."""

    def __init__(
        self,
        protocol: UartProtocol,
        port: str = "simulator",
        history: int = 200,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self.protocol = protocol
        self.port = port
        self.baudrate = 115200
        self._clock = clock
        self._open = False
        self.frames: deque[bytes] = deque(maxlen=history)
        self.last: tuple[int, int] = (0, 0)
        self.fail_next_writes = 0

        self.servo_angles: dict[int, int] = dict(SERVO_HOME_ANGLES)
        self.servo_sequence_active = False
        self.sequence_wait_ms = 0
        self._sequence_stage = 0
        self._sequence_deadline = 0.0

        self.led_random_requests = 0
        self.last_led_command: str | None = None
        self._rx_buffer = bytearray()

    def open(self) -> None:
        self._open = True

    def close(self) -> None:
        self._open = False

    @property
    def is_open(self) -> bool:
        return self._open

    @property
    def sequence_active(self) -> bool:
        # Mantener el estado simulado sincronizado con el reloj incluso
        # cuando el consumidor consulta el estado sin leer el puerto RX.
        self._advance_servo_sequence()
        return self.servo_sequence_active

    def _queue_response(self, line: str) -> None:
        self._rx_buffer.extend((line.rstrip("\r\n") + "\n").encode("utf-8"))

    def _advance_servo_sequence(self) -> None:
        """Avanza la secuencia simulada si el reloj ha alcanzado sus hitos."""
        while (
            self.servo_sequence_active
            and self._clock() >= self._sequence_deadline
        ):
            if self._sequence_stage == 1:
                self.servo_angles[1] = SERVO_LIMITS[1]
                self._sequence_stage = 2
                self._sequence_deadline += self.sequence_wait_ms / 1000.0
                self._queue_response("SERVO_SEQUENCE_STEP_2")
            elif self._sequence_stage == 2:
                self.servo_angles = dict(SERVO_HOME_ANGLES)
                self.servo_sequence_active = False
                self._sequence_stage = 0
                self._queue_response("SERVO_SEQUENCE_DONE")
            else:
                self.servo_sequence_active = False
                self._sequence_stage = 0

    def read_available(self) -> bytes:
        self._advance_servo_sequence()
        if not self._rx_buffer:
            return b""
        data = bytes(self._rx_buffer)
        self._rx_buffer.clear()
        return data

    def write(self, data: bytes) -> None:
        if not self._open:
            raise OSError("puerto simulado cerrado")
        if self.fail_next_writes > 0:
            self.fail_next_writes -= 1
            self._open = False
            raise OSError("fallo de escritura simulado")
        if not isinstance(data, bytes):
            raise OSError("la trama debe ser bytes")

        try:
            command = data.decode("ascii").strip()
        except UnicodeDecodeError as exc:
            raise OSError("orden serie no ASCII") from exc

        if not command:
            raise OSError("orden serie vacía")

        # Las tramas de movimiento se decodifican con el protocolo activo.
        try:
            movement = self.protocol.decode(data)
        except ValueError:
            movement = None

        if movement is not None:
            self.last = movement
            self._queue_response(
                f"RECEIVED -> Throttle: {movement[1]} Steering: {movement[0]}"
            )

        elif command.startswith("SERVO,"):
            parts = command.split(",")
            if len(parts) != 3:
                raise OSError("formato SERVO inválido")
            try:
                servo = int(parts[1], 10)
                angle = int(parts[2], 10)
            except ValueError as exc:
                raise OSError("valores SERVO inválidos") from exc
            if servo not in SERVO_LIMITS:
                raise OSError("identificador de servo inválido")
            if not 0 <= angle <= SERVO_LIMITS[servo]:
                raise OSError("ángulo de servo fuera de rango")
            self.servo_sequence_active = False
            self._sequence_stage = 0
            self.servo_angles[servo] = angle
            self._queue_response(f"SERVO_ACCEPTED,{servo},{angle}")

        elif command.startswith("SERVO_SEQ,"):
            parts = command.split(",")
            if len(parts) != 2:
                raise OSError("formato SERVO_SEQ inválido")
            try:
                wait_ms = int(parts[1], 10)
            except ValueError as exc:
                raise OSError("tiempo SERVO_SEQ inválido") from exc
            if not 0 <= wait_ms <= MAX_SERVO_SEQUENCE_WAIT_MS:
                raise OSError("tiempo SERVO_SEQ fuera de rango")
            self.sequence_wait_ms = wait_ms
            self.servo_angles[2] = SERVO_LIMITS[2]
            self.servo_sequence_active = True
            self._sequence_stage = 1
            self._sequence_deadline = self._clock() + wait_ms / 1000.0
            self._queue_response(f"SERVO_SEQUENCE_STARTED,{wait_ms}")
            self._advance_servo_sequence()

        elif command == "SERVO_HOME":
            self.servo_sequence_active = False
            self._sequence_stage = 0
            self.servo_angles = dict(SERVO_HOME_ANGLES)
            self._queue_response("SERVO_HOME_ACCEPTED")

        elif command.startswith("SERVO_HOME,"):
            parts = command.split(",")
            if len(parts) != 2:
                raise OSError("formato SERVO_HOME inválido")
            try:
                servo = int(parts[1], 10)
            except ValueError as exc:
                raise OSError("identificador SERVO_HOME inválido") from exc
            if servo not in SERVO_LIMITS:
                raise OSError("identificador SERVO_HOME inválido")
            self.servo_sequence_active = False
            self._sequence_stage = 0
            self.servo_angles[servo] = SERVO_HOME_ANGLES[servo]
            self._queue_response(f"SERVO_HOME_ACCEPTED,{servo}")

        elif command == "SERVO_CANCEL":
            was_active = self.servo_sequence_active
            self.servo_sequence_active = False
            self._sequence_stage = 0
            if was_active:
                self._queue_response("SERVO_SEQUENCE_CANCELLED")
            self._queue_response("SERVO_CANCEL_ACCEPTED")

        elif command == "LED_RANDOM":
            self.led_random_requests += 1
            self.last_led_command = command
            self._queue_response("LED_RANDOM_ACCEPTED")

        elif command == "STOP":
            self.last = (0, 0)
            was_active = self.servo_sequence_active
            self.servo_sequence_active = False
            self._sequence_stage = 0
            self._queue_response("STOP_ACCEPTED")
            if was_active:
                self._queue_response("SERVO_SEQUENCE_CANCELLED")

        else:
            raise OSError(f"orden serie simulada desconocida: {command!r}")

        # Registrar únicamente tramas aceptadas por el simulador.
        self.frames.append(data)


# ---------------------------------------------------------------------------
# Detección de puertos
# ---------------------------------------------------------------------------
PREFERRED_PORT = "/dev/xera-esp32"
PORT_RE = re.compile(r"^/dev/(ttyACM\d+|ttyUSB\d+)$")


def list_serial_ports() -> list[dict]:
    """Devuelve puertos ttyACM/ttyUSB candidatos. Sin pyserial, devuelve []."""
    try:
        from serial.tools import list_ports
    except ImportError:
        log.warning("pyserial no está instalado; no se pueden enumerar puertos USB")
        return []

    result: list[dict] = []
    for port in sorted(list_ports.comports(), key=lambda item: item.device):
        if PORT_RE.match(port.device):
            result.append({
                "device": port.device,
                "description": port.description or "",
                "vid": port.vid,
                "pid": port.pid,
            })
    return result


class PySerialTransport(Transport):
    """Puerto USB-serie real. Lectura no bloqueante y escritura acotada."""

    def __init__(self, port: str, baudrate: int = 115200) -> None:
        self.port = port
        self.baudrate = baudrate
        self._ser = None

    def open(self) -> None:
        try:
            import serial
        except ImportError as exc:
            raise OSError(
                "pyserial no está instalado; ejecuta pip install -r requirements.txt"
            ) from exc

        if self.is_open:
            return

        ser = serial.Serial()
        ser.port = self.port
        ser.baudrate = self.baudrate
        ser.timeout = 0
        ser.write_timeout = 0.2
        # Evita transiciones DTR/RTS al abrir el puerto.
        ser.dtr = False
        ser.rts = False
        try:
            ser.open()
        except (serial.SerialException, OSError) as exc:
            try:
                ser.close()
            except Exception:  # noqa: BLE001
                pass
            raise OSError(str(exc)) from exc
        self._ser = ser

    def close(self) -> None:
        ser, self._ser = self._ser, None
        if ser is not None:
            try:
                ser.close()
            except Exception:  # noqa: BLE001
                log.debug("Error ignorado al cerrar el puerto serie", exc_info=True)

    @property
    def is_open(self) -> bool:
        return self._ser is not None and bool(self._ser.is_open)

    def write(self, data: bytes) -> None:
        if not self.is_open:
            raise OSError("puerto serie cerrado")
        try:
            written = self._ser.write(data)
            if written != len(data):
                raise OSError(f"escritura serie incompleta: {written}/{len(data)} bytes")
        except Exception as exc:
            # PySerial SerialException y timeout suelen ser OSError/SerialException.
            self.close()
            if isinstance(exc, OSError):
                raise OSError(str(exc)) from exc
            raise OSError(f"error de escritura serie: {exc}") from exc

    def read_available(self) -> bytes:
        if not self.is_open:
            return b""
        try:
            count = self._ser.in_waiting
            return self._ser.read(count) if count else b""
        except Exception as exc:  # noqa: BLE001
            self.close()
            log.warning("error leyendo puerto serie: %s", exc)
            return b""


# ---------------------------------------------------------------------------
# Controlador serie
# ---------------------------------------------------------------------------
class SerialController:
    """Valida, codifica, transmite y supervisa la conexión con el ESP32-S3."""

    RETRY_INTERVAL_S = 1.0

    def __init__(
        self,
        protocol: UartProtocol | None = None,
        transport: Transport | None = None,
        transport_factory: Callable[[str, int], Transport] | None = None,
        port: str = "auto",
        baudrate: int = 115200,
        ports_provider: Callable[[], list[dict]] = list_serial_ports,
        clock: Callable[[], float] = time.monotonic,
        preferred_port: str | None = PREFERRED_PORT,
    ) -> None:
        self._lock = threading.RLock()
        self.protocol = protocol or CsvProtocol()
        self.transport = transport
        self._factory = transport_factory
        self.port = port
        self.baudrate = baudrate
        self._ports = ports_provider
        self._preferred = preferred_port
        self._clock = clock
        self._last_attempt = -1e9

        self.last_sent: tuple[int, int] = (0, 0)
        self.frames_sent = 0
        self.reconnects = 0
        self.last_error: str | None = None
        self.last_rx = ""
        self._rx_buffer = bytearray()

        self._servo_sequence_active = False
        self._servo_sequence_deadline = 0.0

        if self.transport is None and self._factory is None:
            self.transport = SimulatedTransport(self.protocol, clock=self._clock)

    # ------------------------------------------------------------------
    # Estado
    # ------------------------------------------------------------------
    @property
    def connected(self) -> bool:
        return self.transport is not None and self.transport.is_open

    @property
    def servo_sequence_active(self) -> bool:
        with self._lock:
            if isinstance(self.transport, SimulatedTransport):
                return self.transport.sequence_active
            if (
                self._servo_sequence_active
                and self._clock() >= self._servo_sequence_deadline
            ):
                self._servo_sequence_active = False
            return self._servo_sequence_active

    # ------------------------------------------------------------------
    # Conexión y reconexión
    # ------------------------------------------------------------------
    def resolve_port(self) -> str | None:
        if self.port != "auto":
            return self.port
        if self._preferred and os.path.exists(self._preferred):
            return self._preferred
        found = self._ports()
        return found[0]["device"] if found else None

    def connect(self) -> bool:
        with self._lock:
            return self._connect_locked()

    def _connect_locked(self) -> bool:
        self._last_attempt = self._clock()

        if self._factory is not None:
            resolved = self.resolve_port()
            if resolved is None:
                self.last_error = (
                    "no se detecta ningún puerto USB-serie (¿ESP32 conectado?)"
                )
                return False

            if (
                self.transport is None
                or self.transport.port != resolved
                or self.transport.baudrate != self.baudrate
            ):
                if self.transport is not None:
                    self.transport.close()
                self.transport = self._factory(resolved, self.baudrate)

        if self.transport is None:
            self.last_error = "no hay transporte serie configurado"
            return False

        try:
            self.transport.open()
            self.last_error = None
            return self.transport.is_open
        except OSError as exc:
            self.last_error = str(exc)
            log.warning("no se pudo abrir el puerto serie: %s", exc)
            return False

    def ensure_connected(self) -> bool:
        """Reintenta abrir el puerto, como máximo una vez por intervalo."""
        with self._lock:
            if self.connected:
                return True
            if self._clock() - self._last_attempt < self.RETRY_INTERVAL_S:
                return False
            ok = self._connect_locked()
            if ok:
                self.reconnects += 1
                log.info("puerto serie conectado: %s", self.transport.port)
            return ok

    def close(self) -> None:
        with self._lock:
            if self.transport is not None:
                self.transport.close()

    def reconfigure(self, port: str, baudrate: int, protocol: str) -> None:
        proto = get_protocol(protocol)
        if not isinstance(port, str) or not port:
            raise ValueError("port debe ser una cadena no vacía")
        if isinstance(baudrate, bool) or not isinstance(baudrate, int) or baudrate <= 0:
            raise ValueError("baudrate debe ser un entero positivo")

        with self._lock:
            changed = (port, baudrate) != (self.port, self.baudrate)
            self.protocol = proto
            self.port = port
            self.baudrate = baudrate
            if isinstance(self.transport, SimulatedTransport):
                self.transport.protocol = proto
                self.transport.baudrate = baudrate
            if changed and self.transport is not None:
                self.transport.close()
                self._last_attempt = -1e9

    def set_protocol(self, name: str) -> None:
        self.reconfigure(self.port, self.baudrate, name)

    # ------------------------------------------------------------------
    # Escritura común
    # ------------------------------------------------------------------
    def _write_frame(self, frame: bytes) -> bool:
        with self._lock:
            if not self.connected:
                self.last_error = self.last_error or "puerto serie desconectado"
                return False
            try:
                self.transport.write(frame)
            except OSError as exc:
                self.last_error = str(exc)
                log.error("error de escritura serie: %s", exc)
                return False
            self.frames_sent += 1
            self.last_error = None
            return True

    # ------------------------------------------------------------------
    # Movimiento
    # ------------------------------------------------------------------
    def send(self, x: object, y: object) -> bool:
        xi, yi = validate_xy(x, y)
        frame = self.protocol.encode(xi, yi)
        ok = self._write_frame(frame)
        if ok:
            with self._lock:
                self.last_sent = (xi, yi)
        return ok

    # ------------------------------------------------------------------
    # Validación de órdenes de actuadores
    # ------------------------------------------------------------------
    @staticmethod
    def _strict_int(value: object, name: str) -> int:
        if isinstance(value, bool) or not isinstance(value, int):
            raise ValueError(f"{name} debe ser un entero")
        return value

    def set_servo(self, servo: object, angle: object) -> bool:
        servo_id = self._strict_int(servo, "servo")
        target = self._strict_int(angle, "angle")
        if servo_id not in SERVO_LIMITS:
            raise ValueError("servo debe ser 1 o 2")
        if not 0 <= target <= SERVO_LIMITS[servo_id]:
            raise ValueError(
                f"angle fuera de rango para servo {servo_id} "
                f"(0..{SERVO_LIMITS[servo_id]})"
            )
        ok = self._write_frame(
            f"SERVO,{servo_id},{target}\n".encode("ascii")
        )
        if ok:
            with self._lock:
                self._servo_sequence_active = False
        return ok

    def start_servo_sequence(self, wait_ms: object = 1000) -> bool:
        wait = self._strict_int(wait_ms, "wait_ms")
        if not 0 <= wait <= MAX_SERVO_SEQUENCE_WAIT_MS:
            raise ValueError(
                f"wait_ms debe estar entre 0 y {MAX_SERVO_SEQUENCE_WAIT_MS}"
            )
        ok = self._write_frame(
            f"SERVO_SEQ,{wait}\n".encode("ascii")
        )
        if ok:
            with self._lock:
                self._servo_sequence_active = True
                self._servo_sequence_deadline = (
                    self._clock() + (2 * wait / 1000.0) + 0.25
                )
        return ok

    def home_servo(self, servo: object) -> bool:
        servo_id = self._strict_int(servo, "servo")
        if servo_id not in SERVO_LIMITS:
            raise ValueError("servo debe ser 1 o 2")
        ok = self._write_frame(
            f"SERVO_HOME,{servo_id}\n".encode("ascii")
        )
        if ok:
            with self._lock:
                self._servo_sequence_active = False
        return ok

    def home_servos(self) -> bool:
        ok = self._write_frame(b"SERVO_HOME\n")
        if ok:
            with self._lock:
                self._servo_sequence_active = False
        return ok

    def cancel_servo_sequence(self) -> bool:
        ok = self._write_frame(b"SERVO_CANCEL\n")
        if ok:
            with self._lock:
                self._servo_sequence_active = False
        return ok

    # ------------------------------------------------------------------
    # LEDs decorativos
    # ------------------------------------------------------------------
    def trigger_random_led_effect(self) -> bool:
        return self._write_frame(b"LED_RANDOM\n")

    # ------------------------------------------------------------------
    # Parada de emergencia
    # ------------------------------------------------------------------
    def stop(self) -> bool:
        """Envía STOP dedicado; el firmware debe detener motores sin rampa."""
        ok = self._write_frame(b"STOP\n")
        if ok:
            with self._lock:
                self.last_sent = (0, 0)
                self._servo_sequence_active = False
        return ok

    # ------------------------------------------------------------------
    # Lectura de respuestas del ESP32
    # ------------------------------------------------------------------
    def poll_rx(self) -> None:
        with self._lock:
            if self.transport is None:
                return
            data = self.transport.read_available()
            if data:
                self._rx_buffer.extend(data)

            while b"\n" in self._rx_buffer:
                raw_line, _, remainder = self._rx_buffer.partition(b"\n")
                self._rx_buffer = bytearray(remainder)
                line = raw_line.decode("utf-8", "replace").strip()
                if not line:
                    continue
                self.last_rx = line[:120]
                if line.startswith(("SERVO_SEQUENCE_DONE", "SERVO_SEQUENCE_CANCELLED")):
                    self._servo_sequence_active = False

    # ------------------------------------------------------------------
    # Estado
    # ------------------------------------------------------------------
    def status(self) -> dict:
        with self._lock:
            transport = self.transport
            result = {
                "connected": self.connected,
                "simulated": isinstance(transport, SimulatedTransport),
                "port": (
                    transport.port
                    if transport is not None and transport.port
                    else self.port
                ),
                "baudrate": self.baudrate,
                "protocol": self.protocol.name,
                "last_sent": {"x": self.last_sent[0], "y": self.last_sent[1]},
                "frames_sent": self.frames_sent,
                "reconnects": self.reconnects,
                "last_rx": self.last_rx,
                "servo_sequence_active": self.servo_sequence_active,
                "error": self.last_error,
            }
            if isinstance(transport, SimulatedTransport):
                result["servo_angles"] = dict(transport.servo_angles)
                result["led_random_requests"] = transport.led_random_requests
            return result
