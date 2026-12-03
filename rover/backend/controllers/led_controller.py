"""LEDs de estado de la Raspberry Pi 5 (sysfs).

La Pi 5 tiene dos LEDs de un solo color junto al conector USB-C:
    ACT: verde (por defecto parpadea con la tarjeta SD, trigger `mmc0`)
    PWR: rojo  (por defecto encendido, trigger `default-on`)
Cada "color" del rover se traduce a una combinación de ambos LEDs. Mientras los
controlamos se pone su *trigger* a `none` y se restaura al apagar el servicio.

Sin sudo: por defecto solo root puede escribir en ellos; `install.sh` instala una
regla udev que los da al grupo `gpio`. En un PC (o sin permisos) es un no-op silencioso.
"""
from __future__ import annotations

import logging
from pathlib import Path

log = logging.getLogger(__name__)

SYSFS_LEDS = Path("/sys/class/leds")
LEDS = ("ACT", "PWR")  # (verde, rojo)
COLORS = {
    "off": (0, 0),
    "green": (1, 0),
    "red": (0, 1),
    "yellow": (1, 1),  # ambos encendidos
}


class LedController:
    def __init__(self, root: Path = SYSFS_LEDS, enabled: bool = True):
        self.root = Path(root)
        self.enabled = enabled
        self.color: str | None = None
        self._saved_triggers: dict[str, str] = {}

    @property
    def available(self) -> bool:
        return self.enabled and any((self.root / n).exists() for n in LEDS)

    @staticmethod
    def _active_trigger(text: str) -> str:
        for word in text.split():
            if word.startswith("[") and word.endswith("]"):
                return word[1:-1]
        return "none"

    def _write(self, path: Path, value: str) -> None:
        path.write_text(value)

    def set_color(self, color: str) -> bool:
        """Pone los LEDs en ese color. Devuelve True si cambió algo."""
        if not self.enabled or color == self.color:
            return False
        values = COLORS[color]
        try:
            for name, value in zip(LEDS, values):
                led = self.root / name
                if not led.exists():
                    continue
                trig = led / "trigger"
                if trig.exists():
                    if name not in self._saved_triggers:
                        self._saved_triggers[name] = self._active_trigger(trig.read_text())
                    self._write(trig, "none")
                self._write(led / "brightness", str(value))
        except OSError as exc:  # sin permisos u otro fallo: no molestar más
            log.warning("LEDs desactivados (%s)", exc)
            self.enabled = False
            return False
        self.color = color
        return True

    def restore(self) -> None:
        """Devuelve cada LED a su trigger original (SD para ACT, encendido para PWR)."""
        if not self.enabled or self.color is None:
            return
        try:
            self.set_color("off")
            for name, trigger in self._saved_triggers.items():
                if trigger != "none":
                    self._write(self.root / name / "trigger", trigger)
        except OSError:
            pass
        self.color = None
