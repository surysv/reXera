from backend.controllers.led_controller import LEDS, LedController


def make_sysfs(tmp_path, triggers=None):
    # Como en la Pi 5: ACT parpadea con la SD, PWR encendido fijo
    triggers = triggers or {"ACT": "none [mmc0] timer", "PWR": "none default-on [default-on]"}
    for name in LEDS:
        d = tmp_path / name
        d.mkdir()
        (d / "brightness").write_text("0")
        if name in triggers:
            (d / "trigger").write_text(triggers[name])
    return tmp_path


def val(root, name):
    return (root / name / "brightness").read_text()


def test_green_lights_act_only(tmp_path):
    root = make_sysfs(tmp_path)
    leds = LedController(root)
    assert leds.set_color("green") is True
    assert (val(root, "ACT"), val(root, "PWR")) == ("1", "0")
    assert (root / "ACT" / "trigger").read_text() == "none"   # sin parpadeo de la SD
    assert (root / "PWR" / "trigger").read_text() == "none"


def test_red_lights_pwr_only(tmp_path):
    root = make_sysfs(tmp_path)
    LedController(root).set_color("red")
    assert (val(root, "ACT"), val(root, "PWR")) == ("0", "1")


def test_no_rewrite_when_color_unchanged(tmp_path):
    leds = LedController(make_sysfs(tmp_path))
    assert leds.set_color("red") is True
    assert leds.set_color("red") is False


def test_restore_returns_original_triggers(tmp_path):
    root = make_sysfs(tmp_path)
    leds = LedController(root)
    leds.set_color("green")
    leds.restore()
    assert (root / "ACT" / "trigger").read_text() == "mmc0"
    assert (root / "PWR" / "trigger").read_text() == "default-on"


def test_no_leds_on_a_pc_is_a_noop(tmp_path):
    leds = LedController(tmp_path / "no-existe")
    assert leds.available is False
    leds.set_color("green")
    leds.restore()


def test_permission_error_disables_leds(tmp_path, monkeypatch):
    root = make_sysfs(tmp_path)
    leds = LedController(root)

    def boom(self, path, value):
        raise PermissionError("denegado")

    monkeypatch.setattr(LedController, "_write", boom)
    assert leds.set_color("green") is False
    assert leds.enabled is False


def test_disabled_in_config_does_nothing(tmp_path):
    root = make_sysfs(tmp_path)
    LedController(root, enabled=False).set_color("green")
    assert val(root, "ACT") == "0"


def test_demo_mode_never_touches_real_leds():
    from backend.config import Settings
    from backend.main import create_app

    app = create_app(Settings(demo=True), "/tmp/_unused_rover.yaml")
    assert app.state.leds.enabled is False
