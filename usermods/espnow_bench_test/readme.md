# ESP-NOW IDF 5.5 Bench-Test Usermod (`espnow_bench_test`)

Temporary hardware validation usermod for WLED hybrid Wi-Fi + ESP-NOW sync on ESP-IDF 5.5 (`esp32`, `esp32c3`, `esp32s3`, `esp32c5`).

## Build & Setup

1. Add `espnow_bench_test` to `custom_usermods` in your `platformio_override.ini` env and ensure `-D WLED_DEBUG` is enabled so UART logs (`115200` baud) are printed:
   ```ini
   custom_usermods = espnow_bench_test
   build_flags = ... -D WLED_DEBUG
   ```
2. Flash **Node A (Bridge TX)** and **Node B (Node RX)**.
3. On **both** nodes:
   * **Wi-Fi Settings → ESP-NOW Wireless**: check **Enable ESP-NOW** (no manual MAC linking needed; bench packets are intercepted in `onEspNowMessage`).
   * **Usermod Settings → EspNowBench**: check **enabled**.
4. Configure roles:
   * **Node A (Bridge TX):** Connected to your 2.4 GHz test AP (say Ch 6). Set `role = Bridge (TX)`, `rendezvousCh = 1` (pick a channel different from your AP!), `intervalMs = 2000`, `waitTimeMs = 5`.
   * **Node B (Node RX):** Clear Wi-Fi SSID (so WLED’s 18 s reconnect loop does not fight channel switches). Set `role = Node (RX)`, `rendezvousCh = 1` (for Test 1) or your AP’s initial channel (for Test 3).

---

## Bench Tests

### Test 1 — `esp_now_switch_channel_tx()` & `wait_time_ms` Sweep
* Set `rendezvousCh = 1` on both nodes (while AP is on Ch 6), enable `sweepWait = true` on Node A.
* Watch Node A `[ENBench][TX]` / `[ENBench][TX-SUM]` and Node B `[ENBench][RX]` logs.
* Repeat with **Wi-Fi Settings → Disable Wi-Fi sleep** (`noWifiSleep`) both **checked** (`WIFI_PS_NONE`) and **unchecked** (`WIFI_PS_MIN_MODEM`).
* **Check:** Minimum `waitTimeMs` where Node B gets 100% of beacons, and compare `lastTx` vs `lastDur` (µs) in `ACTION_TX`.

### Test 2 — Stability & UDP Broadcast Drop Rate Under Load (`#4063`)
* Disable `sweepWait`, set `waitTimeMs = 5`, `intervalMs = 2000` on Node A.
* Open Node A’s WLED Web UI (live tab) and run this Python one-liner on your PC (sends 20 pkt/s UDP broadcasts to port `21324` with magic `0xEB 0x54`):
  ```powershell
  python -c "import socket,struct,time; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET,socket.SO_BROADCAST,1); seq=0
  while True:
   seq+=1; s.sendto(b'\xeb\x54'+struct.pack('>I',seq),('255.255.255.255',21324)); time.sleep(0.05)"

   python -c "import socket,struct,time; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET,socket.SO_BROADCAST,1); seq=0; exec('while True:\n seq+=1; s.sendto(b\x27\xeb\x54\x27+struct.pack(\x27>I\x27,seq),(\x27255.255.255.255\x27,21324)); time.sleep(0.05)')"
  ```
* Let it run 5–10 min and inspect `udp(rx=... lost=... drop=...)` in `[ENBench][TX-SUM]` and the Info modal.
* Reset counters anytime via `POST http://<node-a-ip>/json/state` with `{"EspNowBench":{"reset":true}}`.

### Test 3 — Router Channel Switch (`WIFI_EVENT_HOME_CHANNEL_CHANGE`)
* Set Node B `rendezvousCh` to match your AP’s **current** channel (e.g. `6`), save & reboot Node B so it receives Node A’s 1 Hz `[ENBench][RX] HB` packets on Ch 6.
* Switch your AP manually from Ch 6 → Ch 11.
* **Check:**
  1. On Node A: does `EVT HOME_CHANNEL_CHANGE: 6 -> 11` fire (CSA) or does it recover via poll/reconnect, and does `CHAN_MOVE` to `oldCh=6` return `ESP_OK`?
  2. On Node B: does it receive `CHAN_MOVE`, switch to Ch 11, and print `RE-SYNCED on Ch 11!`?

### Test 4 — `WLED-AP` (`APSTA`) Channel Switching & ESP32-C5 Band Switching
* On Node B (no Wi-Fi configured, so `WLED-AP` is active on Ch 1):
  * Test each `apTestMode` (`0 = Direct set_channel`, `1 = Stop WLED-AP`, `2 = Move WLED-AP ch`) by triggering a channel switch via Test 3 or via JSON (`{"EspNowBench":{"setCh":11}}` while connected to `WLED-AP`).
  * Inspect `[ENBench][RX] Switch(...) reqCh=11 actualCh=... err=...` to see which mode succeeds cleanly on IDF 5.5.
* On **ESP32-C5**:
  * Connect Node A to 5 GHz Wi-Fi and confirm it detects `homeCh > 14`.
  * Run Node B (C5) with `force2gOnRx = true` and verify `[ENBench][C5] esp_wifi_set_band_mode(2G_ONLY) -> ESP_OK` receives 2.4 GHz beacons from a classic/C3/S3 Bridge.
