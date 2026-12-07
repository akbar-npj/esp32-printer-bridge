# esp32-printer-bridge

Firmware for a **WT32-ETH01** that gives a wired network printer a Wi-Fi link,
so it can sit on the LAN of the msm8916 router
([msm8916-openwrt](https://github.com/akbar-npj/msm8916-openwrt), see its
`Docs/Printing.md`) even though that board has no Ethernet port.

```
   printer ──eth── WT32-ETH01 (Wi-Fi station) ~~~~ mifib-v12 (AP, 192.168.8.1)
                                                            │
                                                   phone / laptop
```

The printer ends up with a normal DHCP lease from the router's `dnsmasq`, on
the router's LAN subnet. Nothing has to change on the router: no second SSID,
no concurrent AP+STA, no extra subnet, no masquerade.

This is Espressif's `examples/network/sta2eth`, vendored with the WT32-ETH01
board settings. It is **not** a fork of `esp32_eth_wifi_bridge`: that project
runs the ESP32 as an access point and cannot join an existing network.

## How it works, and what it costs

`sta2eth` is a **1-1 bridge**: it pretends its station interface has the
Ethernet NIC's MAC address and rewrites MAC addresses in both directions
(`main/ethernet_iface.c`, `mac_spoof()`). That is what lets it bridge over
three-address Wi-Fi without WDS/4-address support.

Consequences you must respect:

- **Exactly one device** on the Ethernet port. No switch with several devices.
- **The printer must use DHCP.** Both MACs are learned only by parsing DHCP
  packets; a static-IP printer never sends any, so the bridge learns nothing
  and silently forwards nothing. Give the printer a *static lease* on the
  router instead (keyed to the MAC the router sees, which is the ESP32's
  station MAC, not the printer's).
- **IPv4 and ARP only.** The rewrite handles `0x0800` and `0x0806`; IPv6 is
  not translated.

## Hardware

WT32-ETH01 (ESP32 + LAN8720). Pin map assumed by `sdkconfig.defaults`:

| Signal | GPIO |
| --- | --- |
| RMII MDC | 23 |
| RMII MDIO | 18 |
| PHY address | 1 |
| PHY power enable | 16 |
| PHY reset | none (`-1`) |
| RMII 50 MHz clock | input on GPIO 0, from the PHY |
| Status LED | 2 (so the reconfigure button is disabled) |

`components/ethernet_init` is patched to drive the PHY supply high before the
driver probes the PHY; without it the PHY reads as absent and
`esp_eth_driver_install` fails.

## Build and flash

ESP-IDF 5.5 lives at `~/esp/esp-idf`. See [docs/TOOLCHAIN.md](docs/TOOLCHAIN.md)
for how it was installed and why the Python version is pinned.

```sh
tools/build.sh                 # idf.py build
tools/flash.sh /dev/ttyUSB0    # flash + serial monitor
```

First build takes a few minutes; after that it is incremental.

## Wi-Fi setup

1. Power the board with a laptop plugged into its Ethernet port (instead of
   the printer).
2. The board runs a DHCP server and answers at <http://wifi.settings>.
3. Enter the router's SSID and password. The board reboots and joins.
4. Move the cable to the printer.

If the stored credentials stop working, the board falls back to this setup
mode by itself after the connection fails.

## Verifying from the router

```sh
# the printer's lease, as the router sees it
cat /tmp/dhcp.leases

# raw-socket print port and the brscan scan port
nc -w3 <printer-ip> 9100 </dev/null && echo print-ok
nc -w3 <printer-ip> 54921 </dev/null && echo scan-ok
```

Then point CUPS at it: `lpadmin -p KM1590 -E -v socket://<printer-ip>:9100 -m <ppd>`.

## Layout

```
CMakeLists.txt          IDF project
sdkconfig.defaults      board + example configuration (the part we own)
main/                   sta2eth sources, from IDF 5.5 examples/network/sta2eth
components/
  ethernet_init/        vendored; + PHY power GPIO support
  dns_server/           vendored; captive-portal DNS for the setup page
docs/
  TOOLCHAIN.md          IDF install, Python pinning, PlatformIO removal
  UPSTREAM-EXAMPLE.md   the example's own README, for provenance
tools/
  build.sh  flash.sh
```

Upstream: `examples/network/sta2eth`, ESP-IDF 5.5.4. Changes against it, all
kept small so the sources stay diffable against a future IDF release:

- `sdkconfig.defaults` — WT32-ETH01 board settings.
- `components/ethernet_init` — PHY power GPIO (`Kconfig.projbuild` and
  `ethernet_init.c`).
- `main/idf_component.yml` — drops the two `${IDF_PATH}/examples/...` path
  dependencies, because both components are vendored.
- `main/CMakeLists.txt` — names `ethernet_init dns_server` in `PRIV_REQUIRES`,
  which the managed dependencies used to do implicitly.
