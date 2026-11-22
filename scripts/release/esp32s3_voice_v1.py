#!/usr/bin/env python3
"""XiaoZhi ESP32-S3 Voice v1.0 (SPuC S3 N16R8 DualMic, 2K.6f-opus-core1): rebuild and identify.

Release data: docs/esp32s3-voice-v1.0/ (build-options.json, dependencies.lock, sdkconfig copy,
SHA256SUMS of the validated images). Never flashes and never writes the device.

  build                 rebuild the validated configuration into ./build (changes ./sdkconfig and
                        ./build like scripts/build.py does). Uses BOARD_NAME
                        spuc-s3-n16r8-dualmic-st7789 (the SKU of the installed device), not the
                        variant name. Requires ESP-IDF release/v6.0 @ 90f35139 exported.
  compare BIN ELF       compare an image with the released xiaozhi.bin. The images embed the
                        compile time/date and the ELF SHA-256 (CONFIG_APP_COMPILE_TIME_DATE=y),
                        so a rebuild is accepted when it differs ONLY in the app descriptor and the
                        image checksum/hash trailer.
  hash FILE             print the SHA-256 of FILE and whether it is a released image.
  verify-device PORT    read ota_0 (0x20000, size of the released image) with esptool read-flash
                        and compare its SHA-256. esptool resets the chip into download mode to
                        read (the app stops until the next reset); read-only for the flash.
"""
import hashlib, json, os, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REL = ROOT / "docs/esp32s3-voice-v1.0"
OTA0 = 0x20000


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def released():
    out = {}
    for line in (REL / "SHA256SUMS").read_text().splitlines():
        h, name = line.split(None, 1)
        out[name.strip()] = h
    return out


def check_release_files():
    r = released()
    for n in ("dependencies.lock", "sdkconfig.esp32s3-voice-v1.0", "build-options.json"):
        assert sha(REL / n) == r[n], f"{n} does not match SHA256SUMS"
    return r


def build():
    check_release_files()
    opts = json.loads((REL / "build-options.json").read_text())
    lock = ROOT / "dependencies.lock"
    if not lock.exists() or sha(lock) != sha(REL / "dependencies.lock"):
        if lock.exists():
            shutil.copy2(lock, ROOT / "dependencies.lock.before-esp32s3-voice-v1")
            print("existing dependencies.lock saved as dependencies.lock.before-esp32s3-voice-v1")
        shutil.copy2(REL / "dependencies.lock", lock)
    spec = __import__("importlib.util").util.spec_from_file_location("canonical", ROOT / "scripts/build.py")
    b = __import__("importlib.util").util.module_from_spec(spec)
    spec.loader.exec_module(b)
    os.environ.pop("IDF_TARGET", None)
    os.chdir(ROOT)
    b._prepare_target(opts["target"], False)
    b._configure_build(opts["target"], opts["sdkconfig_append"], opts["board_name"], False)
    b._run_idf("build", preview=False)
    cfg = lambda p: sorted(l for l in Path(p).read_text().splitlines() if l and not l.startswith("#"))
    same_cfg = cfg(ROOT / "sdkconfig") == cfg(REL / "sdkconfig.esp32s3-voice-v1.0")
    print("sdkconfig equal to the release:", same_cfg)
    compare(ROOT / "build/xiaozhi.bin", ROOT / "build/xiaozhi.elf")


def compare(binp, elf):
    r = released()
    new = Path(binp).read_bytes()
    print("sha256", sha(binp), "(release", r["xiaozhi.bin"] + ")")
    if sha(binp) == r["xiaozhi.bin"]:
        print("IDENTICAL to the released image"); return True
    ref = Path(os.environ.get("ESP32S3_VOICE_V1_BIN", ROOT / "build/xiaozhi.bin.release"))
    if not ref.exists():
        print(f"released image not available locally: set ESP32S3_VOICE_V1_BIN to the archived xiaozhi.bin")
        return False
    old = ref.read_bytes()
    assert sha(ref) == r["xiaozhi.bin"], "ESP32S3_VOICE_V1_BIN is not the released image"
    if len(old) != len(new):
        print("DIFFERENT size: not the released code"); return False
    diffs = [i for i in range(len(new)) if old[i] != new[i]]
    seg0 = 24 + 8  # first segment starts with esp_app_desc_t (256 bytes)
    allowed = lambda i: (seg0 <= i < seg0 + 256) or i < 24 or i >= len(new) - 64
    bad = [i for i in diffs if not allowed(i)]
    print(f"differing bytes {len(diffs)}; outside app descriptor / header / trailer: {len(bad)}")
    print("ONLY_BUILD_METADATA" if not bad else "CODE OR DATA DIFFERS")
    return not bad


def verify_device(port):
    r = released()
    size = (ROOT / "build/xiaozhi.bin.release").stat().st_size if (ROOT / "build/xiaozhi.bin.release").exists() else 2633536
    with tempfile.TemporaryDirectory() as d:
        out = Path(d) / "ota0.bin"
        subprocess.run([sys.executable, "-m", "esptool", "--port", port, "--after", "no-reset",
                        "read-flash", hex(OTA0), str(size), str(out)], check=True)
        h = sha(out)
    print("ota_0 sha256", h)
    print("INSTALLED = esp32s3-voice-v1.0.0" if h == r["xiaozhi.bin"] else "installed image is NOT v1.0.0")
    print("note: the chip stays in download mode; it runs the app again after a reset or power cycle")


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    if cmd == "build":
        build()
    elif cmd == "compare" and len(sys.argv) == 4:
        sys.exit(0 if compare(sys.argv[2], sys.argv[3]) else 1)
    elif cmd == "hash" and len(sys.argv) == 3:
        h = sha(sys.argv[2]); print(h, "released:" , [k for k, v in released().items() if v == h] or "no")
    elif cmd == "verify-device" and len(sys.argv) == 3:
        verify_device(sys.argv[2])
    else:
        print(__doc__); sys.exit(2)
