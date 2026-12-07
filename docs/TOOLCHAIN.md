# Toolchain

## ESP-IDF

Installed 2026-12-07 at `~/esp/esp-idf`, `release/v5.5`, tools for the `esp32`
target only (about 1.2 GB with `~/.espressif`). It is the SDK, not a project —
projects live under `~/Projects/`.

```sh
export PATH="$HOME/.pyenv/versions/3.11.10/bin:$PATH"
. ~/esp/esp-idf/export.sh
idf.py build
```

`tools/build.sh` and `tools/flash.sh` do the PATH setup and the sourcing for
you; use those rather than exporting by hand.

### The first build is slow

A `--depth 1` clone of IDF does **not** shallow-clone its submodules, and the
build initialises them on demand: `components/esp_wifi/lib` alone is 2.6 GB of
history and the whole set lands in `~/esp/esp-idf/.git/modules` (3 GB). The
first `idf.py build` took **36 minutes** here, almost all of it fetching
submodules over the network; later builds are seconds to a minute. It only
happens once per IDF checkout.

### Why Python 3.11 is pinned

The default `python3` on this machine is **3.15.2** (`~/.pyenv/shims/python3`).
ESP-IDF 5.5 supports 3.9–3.13, so `install.sh` was run with
`~/.pyenv/versions/3.11.10/bin` in front of `PATH`. The IDF Python environment
it created (`~/.espressif/python_env/idf5.5_py3.11_env`) is 3.11, and the
scripts pin the same interpreter so `idf.py` keeps working when the shell's
default Python changes.

Do not delete `~/.pyenv`: it *is* the system `python3`, and it hosts the
`esphome` environment used by other projects.

## PlatformIO was removed (2026-12-07)

`~/.platformio` was deleted to reclaim 11 GB (16 GB → 20 GB free). Nothing in
this project needs it. Two other things did, and this is the record of what
broke:

- **`~/Projects/ESP32Project/sniffer`** — the Racold geyser SPL/DGTO bus
  sniffer, `esp32dev` / ESP-IDF, built with `pio run -t upload`. It will not
  build until PlatformIO is reinstalled:

  ```sh
  pipx install platformio        # or: pip install --user platformio
  cd ~/Projects/ESP32Project/sniffer && pio run
  ```

  The sources, `platformio.ini` and the notes about the vendor partition
  layout are untouched; only the toolchain, frameworks and the
  `~/.platformio/build/racold-sniffer` build directory were removed. A rebuild
  re-downloads the platform and the ESP-IDF package (~2 GB) on first run.

- **`~/Projects/ESP32Project/my_geyser.yaml`** (ESPHome) — unaffected: ESPHome
  runs from `~/.pyenv/versions/esphome` and its build cache is in `~/.esphome`,
  neither of which was touched.

If PlatformIO is reinstalled, the ESP-IDF *framework* it downloads is a second
copy of the SDK. This project's `~/esp/esp-idf` is independent and unaffected.
