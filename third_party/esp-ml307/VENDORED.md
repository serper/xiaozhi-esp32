# Vendored copy of 78/esp-ml307 (provisional)

- Upstream: <https://github.com/78/esp-ml307>, ESP Component Registry `78/esp-ml307`
  version 3.8.2, commit `dea6251764e696ca52658c552f95db1ff60b7c07`.
- Licence: Apache License 2.0 (`LICENSE`, unchanged). Upstream ships no `NOTICE` file.
- Used through `override_path` in `main/idf_component.yml`; the dependency still declares
  `version: 3.8.2`, so dropping the override returns to the registry package.
- `UPSTREAM_CHECKSUMS.json` is the registry package's `CHECKSUMS.json` (renamed so the
  component manager does not treat it as this directory's own). Every file not listed below
  is byte-identical to it; `scripts/tests/test_transport_lifecycle.py` checks that.

## Modified files

Each carries a notice at the top (Apache-2.0, section 4(b)).

| File | Change |
|---|---|
| `include/udp.h` | `virtual bool CallbacksQuiesced() const` (default `true`) |
| `src/esp/esp_udp.h` | shared `Receiver`, bounded stop, receiver cap and counters |
| `src/esp/esp_udp.cc` | same |

Design and rationale: `docs/esp32s3-voice-transport-lifecycle.md`.

## Added files

`VENDORED.md` (this file) and `UPSTREAM_CHECKSUMS.json`.

Not contributed upstream. Remove this directory and the override once an upstream release
contains an equivalent fix.
