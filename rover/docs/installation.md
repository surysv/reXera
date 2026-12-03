# Instalación en la Raspberry Pi 5

## 0. Preparar la tarjeta SD (una vez)
1. En el PC, abre **Raspberry Pi Imager** → *Raspberry Pi 5* → **Raspberry Pi OS Lite (64-bit)**.
2. En la personalización (⚙): nombre de equipo (p. ej. `rover-01`), usuario y contraseña,
   Wi-Fi del taller y **activar SSH**.
3. Graba la SD, arranca la Pi y entra con `ssh <usuario>@rover-01.local`.
4. `sudo apt update && sudo apt full-upgrade -y && sudo apt install -y git` y reinicia.

Raspberry Pi OS usa NetworkManager, que es lo que necesitará la Fase 4 (Wi-Fi AP ↔ cliente).

## 1. Instalar la app

```bash
git clone https://github.com/4space-uniovi/xera.git && cd xera
./install.sh                         # pregunta antes de cada cambio del sistema
./install.sh --dry-run               # solo muestra lo que haría
./install.sh --yes --rover-id 03     # no interactivo; nombre 4SPACE-ROVER-03
./doctor.sh                          # diagnóstico (solo lectura)
./update.sh                          # más adelante: git pull + aplicar cambios
```

El instalador (idempotente: se puede repetir) hace, pidiendo confirmación en cada cambio del sistema:
1. Comprueba ARM64 y las dependencias (`python3-venv`, `v4l-utils`, `git`); ofrece instalarlas con `apt`.
2. Crea `rover/.venv` e instala `requirements.txt`.
3. Comprueba que tu usuario está en los grupos `dialout` (ESP32), `video` (webcam) y `gpio` (LEDs).
4. Instala las reglas udev:
   - `/etc/udev/rules.d/99-4space-xera.rules`: crea `/dev/xera-esp32` (enlace estable al ESP32) y le dice a
     ModemManager que no lo sondee.
   - `/etc/udev/rules.d/99-4space-leds.rules`: da los LEDs `ACT`/`PWR` al grupo `gpio` para usarlos sin root.
5. Guarda el identificador del rover en `rover/config/rover.yaml`.
6. Instala y activa `4space-rover.service` (usuario normal, no root; se reinicia solo si falla).

`doctor.sh` comprueba todo lo anterior y dice cómo arreglar lo que falle.
El firmware del ESP32 **no** se carga desde la Pi: se hace desde un PC con PlatformIO (ver el README del repo).

## Actualizar (`git pull`)
```bash
cd xera && ./update.sh              # trae los cambios y los aplica
./update.sh --dry-run               # solo muestra qué commits llegarían
./update.sh --reinstall             # vuelve a aplicar la instalación aunque estés al día
```
- Si solo cambió la interfaz web (`frontend/`) o la documentación, basta recargar la página: no reinstala ni reinicia.
- Si cambió Python u otra cosa, ejecuta `install.sh --yes` (idempotente: dependencias, regla udev, servicio) y reinicia el servicio.
- Tu configuración (`rover/config/rover.yaml`) no está en git, así que `git pull` nunca la pisa.
- Si tienes cambios locales sin guardar, el script se detiene y te lo dice (haz commit o `git stash`).

**No toca la red ni NetworkManager.** El modo AP llega en la Fase 4.

## Día a día
```bash
systemctl status 4space-rover        # ¿está vivo?
journalctl -u 4space-rover -f        # logs en directo
sudo systemctl restart 4space-rover  # tras cambiar código Python
```
Los cambios en `frontend/` (HTML/CSS/JS) se ven al recargar la página, sin reiniciar nada.

## LEDs de estado (los de la Pi 5, junto al USB-C)
**ACT verde fijo** = ESP32 conectado (la webcam es opcional). **PWR rojo parpadeando** = fallo o ESP32 ausente.
Al parar el servicio vuelven a su comportamiento normal (ACT = actividad de la SD, PWR = encendido).
Se desactivan con `leds.enabled: false` en `config/rover.yaml`.

## Desinstalar
```bash
./scripts/uninstall.sh            # quita el servicio (conserva código y config)
./scripts/uninstall.sh --purge    # además borra .venv
```
