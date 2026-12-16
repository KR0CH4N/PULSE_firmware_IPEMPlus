# IPEM Plus — ESP32-C5 Web Server & Router Wi-Fi Provisioning Plan

> **Scope:** Initialize the **ESP32-C5** as a lightweight web server with its own offline IP address solely for **connecting the IPEM Plus to a user's Wi-Fi router** (SSID/password setup, persistent storage, auto-connect, and safe AP fallback).
>
> **Out of Scope (Separate Implementation):** Live energy dashboard, `/api/readings` telemetry endpoints, and ATM90E36 metering/calibration fixes (tracked separately in [`firmware-audit-report.md`](firmware-audit-report.md)).

---

## 0. Build Prerequisite (Blocking)

`pio run` currently fails before compiling anything. The `esp32-arduino-libs` package cannot unpack because its nested `connectedhomeip` paths exceed the Windows 260-character `MAX_PATH` limit:

```
FileNotFoundError: [Errno 2] No such file or directory:
'C:\Users\bacul\.platformio\.cache\tmp\pkg-installing-...\esp32-arduino-libs\esp32c3\include\
espressif__esp_matter\connectedhomeip\connectedhomeip\src\app\clusters\
camera-av-settings-user-level-management-server\CameraAvSettingsUserLevelManagementCluster.h'
```

This is an environment problem, not a code problem, and **no verification checkpoint in this plan can be run until it is fixed.** Shorten the PlatformIO core path in [`platformio.ini`](../platformio.ini):

```ini
[platformio]
core_dir = C:/.pio
```

Alternatively enable `LongPathsEnabled` under `HKLM:\SYSTEM\CurrentControlSet\Control\FileSystem` and reboot. `core_dir` is the less invasive fix.

---

## 1. Library Stack (Built-In ESP32 Core — Zero External Dependencies)

All required libraries ship inside the `pioarduino` ESP32-C5 Arduino core already configured in [`platformio.ini`](../platformio.ini):

| Library | Role |
| :--- | :--- |
| `WiFi.h` | Access Point (`WIFI_AP`), Router Station (`WIFI_STA`), and Dual (`WIFI_AP_STA`) modes. |
| `WebServer.h` | Built-in synchronous HTTP server on port `80` (stable on ESP32-C5 with zero third-party compatibility risk). |
| `DNSServer.h` | Captive portal DNS responder in AP mode so phones/laptops auto-open the setup page. |
| `Preferences.h` | Persistent ESP32 NVS flash storage for router `ssid` & `password` (survives reboots/power loss). |
| `ESPmDNS.h` | Optional `http://ipem-plus.local` hostname once connected to your router. |

---

## 2. Implementation Conventions (Apply Everywhere)

These are repeated at the top of [`src/NetworkManager.cpp`](../src/NetworkManager.cpp) and must hold in `WebPortal` too.

### 2.1 Rollover-safe timing

Five separate deadlines exist in this design (deferred reboot, reset-button hold, connect timeout, AP grace period, blackout retry interval). All of them compare **elapsed** time, never absolute timestamps:

```cpp
if (millis() - startMs >= durationMs)   // correct
if (millis() > deadlineMs)              // WRONG — breaks after ~49.7 days
```

`millis()` is `uint32_t` and wraps after 49.7 days. A mains energy monitor is expected to run far longer than that, so the wrong form eventually stalls whichever timer uses it.

### 2.2 Error reporting

Every path that returns `false` records a short, user-displayable reason in `lastError` *before* returning. The setup page reads it through `getLastError()` and shows it verbatim, so `Serial.println()` alone is not enough — the user holding a phone never sees Serial. Clear `lastError` on success.

### 2.3 Single-task ownership

`NetworkManager` has no internal locking. **All** `NetworkManager` and `WebPortal` calls must happen inside the one FreeRTOS network task. `getStatus()` and `getApSSID()` return `String` by value; calling them from the Arduino loop task can tear the heap buffer.

### 2.4 One source of truth for the AP address

`startAccessPoint()` is the only place the setup IP is written. Everything else — the DNS responder, every captive-portal `302`, `WebPortal`'s `onNotFound` — reads `WiFi.softAPIP()`. Hardcoding the address in a second place is how the current `192.168.4.1` / `192.168.5.1` split happened (see §8).

### 2.5 Async scan return values are counter-intuitive

`WiFi.scanNetworks(true, showHidden)` returns **`WIFI_SCAN_RUNNING` (`-1`) on success**. `WIFI_SCAN_FAILED` (`-2`) is the only failure. Writing `return WiFi.scanNetworks(...) >= 0;` is always `false` on success and makes `begin()` report a scan failure on every boot while the scan is in fact running.

---

## 3. Wi-Fi & Web Server Boot & Recovery Lifecycle

```text
Power On
  │
  ▼
pinMode(User_Button, INPUT_PULLUP)
Call WiFi.persistent(false) & load SSID + Password from NVS (namespace: "wifi")
  │
  ├── Credentials found ──► Connect to Router (WIFI_STA, ~15 s timeout)
  │                            ├── Connected ──► Start mDNS (ipem-plus.local) + WebServer (:80)
  │                            │                 • WiFi.setAutoReconnect(true) for brief drops
  │                            │                 • MDNS.addService("http","tcp",80)
  │                            └── Failed    ──► Fall back to Offline AP Mode (WIFI_AP_STA)
  │                                              • Every 2–3 min (when AP has 0 clients),
  │                                                retry STA to recover after router power outages
  │
  └── No credentials    ──► Start Offline AP Mode (WIFI_AP_STA)
                               • Static IP via WiFi.softAPConfig(...)  [see §8]
                               • Hotspot SSID: IPEM-Plus-XXXX (last 4 MAC hex chars)
                               • Start DNSServer (port 53, redirect all DNS → WiFi.softAPIP())
                               • Start initial async WiFi.scanNetworks(true)
                               • Start WebServer (:80)
```

* **Why `WIFI_AP_STA` in Offline Mode?** Keeping the station radio enabled alongside the Access Point lets the ESP32-C5 run async `WiFi.scanNetworks(true)` and verify submitted router credentials *before* tearing down the setup hotspot, so the browser can receive either an error message or the newly assigned router IP.
* **Dual-band caveat:** AP and STA share one radio and must share a channel. A scan that sweeps 5 GHz while the AP sits on 2.4 GHz can briefly stutter joined clients, and takes noticeably longer than a single-band scan. Expect this during Phase 1 step 4; it is not a bug.
* **Lockout Protection (`User_Button` on `GPIO28`):** Holding `User_Button` (`GPIO28`, `INPUT_PULLUP`) for `5 s` clears saved Wi-Fi credentials from NVS and reboots back into Offline AP mode **once released** (a pin still held through the reboot would otherwise re-trigger the wipe on the next boot, in a loop).
* **Credentials are never saved before they are proven.** `requestConnect()` stores them in RAM only; `loop()` writes them to NVS after `WL_CONNECTED`. Saving first would persist a mistyped password and make the next boot fail into AP mode with no indication why.

---

## 4. Planned HTTP Routes (Port `80`)

| Endpoint | Method | Purpose |
| :--- | :--- | :--- |
| `/` | `GET` | Serves the Wi-Fi Setup & Connection Status page (stored in flash via `PROGMEM` for single-step upload). |
| `/api/wifi/status` | `GET` | Returns current mode (`AP` / `CONNECTING` / `STA`), connected SSID, assigned IP, `rssi`, `apSsid`, and `lastError` as JSON. Mode must be reconciled against the driver, not read from the cached member — see §5. |
| `/api/wifi/scan` | `GET` | Uses async `WiFi.scanNetworks(true)` / `WiFi.scanComplete()`: returns `202` (`{"scanning":true}`) while `getScanCount()` is `-1`, or `200` with JSON array (`ssid`, `rssi`, `secure`, `channel`) once it is `>= 0`. Calls `clearScanResults()` after serialising. |
| `/api/wifi/connect` | `POST` | Validates JSON `ssid` & `password`, schedules a non-blocking STA connection attempt (`requestConnect`), and immediately returns `200` JSON. Rejected with `409` if an attempt is already in flight. |
| `/api/wifi/reset` | `POST` | Clears saved credentials from NVS, returns `200` JSON first, then schedules a deferred reboot (`~500 ms`) back into Offline AP mode. |
| `/favicon.ico` | `GET` | Returns `204 No Content` to avoid wasted redirect loops. |
| OS captive probes | `GET` | Explicit `302` → `http://` + `getApIP()` in AP mode for `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt`. |
| *(catch-all)* | `onNotFound` | In AP mode, responds with `302` → `http://` + `getApIP()`; in STA mode, returns `404`. |

> **Notes:**
> * Escape SSID strings and `lastError` safely when building JSON (or use `ArduinoJson`). Keep recorded error text free of quotes and backslashes to begin with.
> * Require `application/json` on `POST` routes to block simple HTML form CSRF once in STA mode.
> * Redirect targets read `getApIP()`; no route hardcodes an address (§2.4).

---

## 5. `NetworkManager` API Corrections Required Before `WebPortal`

`WebPortal` consumes these directly, so settle them first or the gaps get hardcoded into route handlers:

| Item | Problem | Fix |
| :--- | :--- | :--- |
| `stopCaptivePortal()` | Defined `bool`, declared `void` — does not compile. | Fixed: definition is now `void`. |
| `startScan()` | Declared but never defined; `begin()` already calls it. | Implement per §2.5. |
| `startCaptivePortal()` | `bool` return with an empty body; `begin()` branches on a garbage value. | Implement. |
| `getScannedNetworkEncryption()` | Returns `bool`. Both values are meaningful, so "invalid index" cannot be reported — the guide's requirement is unsatisfiable as declared. | Widen to `int8_t`: `-1` invalid, `0` open, `1` secure. |
| `getScannedNetwork*()` ×4 | All `const`, so none can record `lastError`, yet all four guides said to "report explicitly". | Commit to documented sentinels (`""`, `0`, `-1`) and drop the `const` conflict. |
| `getStatus()` | Ambiguous in `AP_STA`, where two interfaces are up with two IPs. `mode` also drifts from the driver during auto-reconnect. | Reconcile `mode` against `isConnected()`; pick the reported interface by mode. |
| *(missing)* `getApIP()` | `WebPortal` needs the AP address while in STA mode to build captive redirects; the status snapshot cannot carry both. | Add it. |
| `connectToRouter()`, `scanNetworks()` | Public blocking variants of methods that already have async versions — a 15 s stall if ever called from a handler. No existing callers. | Make both private, or delete `scanNetworks()`. |
| `Preferences` member | Held for the object's lifetime while every credential guide says open/close per transaction. | Use a local `Preferences` in each of the four credential methods. |
| Missing private state | Guides reference `lastError`, pending-connect fields, reboot/grace/retry timers, and a scan flag. None exist. | See the `REQUIRED PRIVATE STATE` block in `NetworkManager.cpp`. |
| Copy semantics | Owns a `DNSServer` and an NVS handle. | `= delete` copy constructor and copy assignment. |

---

## 6. Integration Architecture (Keep DitroniX Code Untouched)

To avoid modifying DitroniX's original [`include/Hardware.h`](../include/Hardware.h) or rewriting [`src/main.cpp`](../src/main.cpp)'s `loop()`:

* **Single-include rule:** Only `src/main.cpp` includes `Hardware.h`. Neither `NetworkManager` nor `WebPortal` includes it — pins (like `User_Button = 28`) are passed via constructor parameters, so there are zero duplicate-symbol linker errors. Drop the constructor's `= 28` default and pass `User_Button` explicitly; the default re-hardcodes the very number this rule exists to avoid.
* **`NetworkManager::begin()` owns its own `pinMode`.** The network task starts before `ConfigureBoard()` runs, so the reset pin would otherwise float for the first seconds of boot and could self-trigger a credential wipe.
* **Background FreeRTOS task:** Spawn a lightweight task in `setup()` to run `network.loop()` and `portal.loop()` continuously. Because Arduino's `delay()` calls `vTaskDelay()`, the web server stays responsive even while DitroniX's original `loop()` runs unchanged.

```text
FreeRTOS Task (WebServer / Wi-Fi)           DitroniX loop() (unchanged)
  ├── network.loop()  → DNS, STA/AP, reset    └── existing ATM90E36 / Serial / RS485 / OLED
  ├── portal.loop()   → server.handleClient()
  └── vTaskDelay(5 ms)
```

**Task parameters — do not leave these to defaults:**

| Parameter | Value | Why |
| :--- | :--- | :--- |
| Stack | `8192` bytes | Wi-Fi init, `DNSServer`, `WebServer` and `String` JSON building overflow the small defaults, and the panic looks like an unrelated crash. |
| Priority | `1` | Above idle, below the Wi-Fi driver. |
| `begin()` failure | Log `lastError`, retry with backoff | Do not fall through to `loop()` on a manager whose AP never came up. |
| Tick delay | `vTaskDelay(pdMS_TO_TICKS(5))` | Confirm `configTICK_RATE_HZ` is 1000; at 100 Hz this rounds to **0 ticks** and the task never yields. |

> **Headless note:** Spawn the Wi-Fi task *before* `while (!Serial);` in `setup()`, or add a timeout to that wait, so a board powered without a USB serial monitor still brings up Wi-Fi.

---

## 7. Target File Structure

| File | Responsibility |
| :--- | :--- |
| `include/NetworkManager.h` + `src/NetworkManager.cpp` | Non-blocking Wi-Fi AP/STA state machine, async scan wrappers, NVS (`Preferences`) credential storage, `DNSServer` captive portal, `ESPmDNS`, blackout retry, deferred reboot, and `User_Button` reset logic. |
| `include/WebPortal.h` + `src/WebPortal.cpp` | `WebServer` initialization, JSON string escaping, captive portal probe/redirect routes, and `/api/wifi/...` handlers. |
| `include/WifiSetupHtml.h` | Minimal HTML/CSS/JS Wi-Fi setup & connection status page (`PROGMEM`). |
| `src/main.cpp` | Minimal glue in `setup()` to start `NetworkManager`, `WebPortal`, and their background FreeRTOS task (original `Hardware.h` and `loop()` untouched). |

---

## 8. Open Design Decisions (To Confirm Before Coding)

- [ ] **Offline AP IP — ACTIVE CONFLICT.** `startAccessPoint()` configures **`192.168.5.1`**; this document and every captive-portal redirect previously assumed **`192.168.4.1`**. Pick one. Once picked, only `startAccessPoint()` names it and everything else reads `WiFi.softAPIP()` (§2.4). Verification steps below say "the AP subnet" rather than a literal for this reason.
- [ ] **Setup SSID:** Confirm `IPEM-Plus-XXXX` — open setup hotspot *(recommended for smooth captive portal UX)* vs. static password. If open, delete the unused `apPassword` member.
- [ ] **MAC source for the SSID suffix:** `WiFi.macAddress()` (station, current) vs. `WiFi.softAPmacAddress()`. They differ, so the suffix will not match the AP MAC a user sees in a Wi-Fi scanner. Only matters if the board gets a printed label.
- [ ] **Post-Connect AP Behavior:** Turn off offline hotspot after a 5–10 s grace period once connected to the router, with automatic fallback + periodic STA retry *(recommended)* vs. keep `AP+STA` always on.
- [ ] **UI Asset Storage:** Embed the setup page in `PROGMEM` *(recommended — 1-step upload)* vs. `LittleFS`.
- [ ] **HTTP Server Choice:** Built-in `WebServer.h` *(recommended for ESP32-C5 stability)* vs. `ESPAsyncWebServer`.

---

## 9. Incremental Implementation Checklist

Execute in strict order—each step compiles and has a concrete verification checkpoint before moving to the next.

### Phase 0 — Unblock the Build
1. - [ ] **Fix the `MAX_PATH` install failure** (§0) by setting `core_dir`.
   - *Verify:* `pio run -e esp32c5` completes the toolchain install and reaches compilation.

### Phase 1 — Offline AP Mode & Web Server Bring-Up
1. - [ ] **Finalize [`include/NetworkManager.h`](../include/NetworkManager.h)**
   - Public API: async scan methods (`startScan()`, `getScanCount()`, `clearScanResults()`, `getScannedNetworkChannel()`), deferred transitions (`requestConnect()`, `requestReboot()`), plus `getApSSID()`, `getApIP()` and `getLastError()`.
   - **Private state** — the part that actually makes the above work, and the part currently missing: `lastError`; `pendingSSID` / `pendingPassword` / `pendingTimeoutMs` / `connectStartMs` / `connectPending`; `rebootArmedMs` / `rebootDelayMs` / `rebootArmed`; `apShutdownArmedMs` / `apShutdownArmed`; `lastRetryMs`; `scanInFlight`.
   - Apply every correction in §5: widen `getScannedNetworkEncryption()` to `int8_t`, make the blocking variants private, drop the `Preferences` member, drop the `= 28` constructor default, `= delete` the copy operations.
   - Keep zero `#include <Hardware.h>` dependency.
   - *Verify:* Header compiles cleanly when included from `src/main.cpp`.
2. - [ ] **Implement Offline AP + Captive Portal DNS in `src/NetworkManager.cpp`**
   - Fix the three build errors first: `stopCaptivePortal()`'s return type *(done)*, the undefined `startScan()`, and `startCaptivePortal()`'s empty `bool` body.
   - `begin()`: add `pinMode(resetButtonPin, INPUT_PULLUP)`, and **put the credential branch in now with the STA path stubbed**, so Phase 2 step 3 fills a hole instead of rewriting a verified method. Stop treating a DNS failure as fatal.
   - `loop()`: implement all six ordered responsibilities from its guide — deferred reboot, DNS pump, reset button, pending connect, AP grace period, blackout retry. The last three are new to this revision of the plan.
   - Start `network` from a FreeRTOS task in `src/main.cpp` (`setup()`) with the §6 task parameters.
   - *Verify:* Flash, join `IPEM-Plus-XXXX`, and confirm the client gets an address on the AP subnet while DitroniX's existing Serial output continues normally.
3. - [ ] **Create `include/WebPortal.h` + `src/WebPortal.cpp` with status & captive portal routes**
   - Set up `WebServer(80)`, JSON-escape helper, `GET /api/wifi/status`, `GET /favicon.ico` (`204`), OS captive-portal probe routes, and mode-aware `onNotFound` (`302` in AP, `404` in STA). All redirects read `getApIP()`.
   - Call `portal.begin()` and `portal.loop()` inside the FreeRTOS task — never from the Arduino loop (§2.3).
   - *Verify:* Join `IPEM-Plus-XXXX`, open `/api/wifi/status` on the AP address, and confirm valid JSON.
4. - [ ] **Add async `GET /api/wifi/scan`**
   - Wrap `getScanCount()`: return `202` `{"scanning":true}` on `-1`, `200` with `[{ssid, rssi, secure, channel}]` on `>= 0`, then `clearScanResults()`. Treat `-2` as an error, not an empty list.
   - *Verify:* Hit the scan route and confirm nearby 2.4 GHz / 5 GHz routers appear without dropping the AP connection. A brief stutter is expected (§3).
5. - [ ] **Create `include/WifiSetupHtml.h` (`PROGMEM`) and wire `GET /`**
   - Embed a minimal HTML/CSS/JS form (`R"rawliteral(...)rawliteral"`) that fetches `/api/wifi/status`, polls `/api/wifi/scan`, lists clickable routers, and submits SSID/password.
   - *Verify:* Join `IPEM-Plus-XXXX` on phone/PC → captive portal opens the setup page and displays status + scanned networks.

### Phase 2 — Router Provisioning, NVS Persistence & Recovery
1. - [ ] **Implement NVS storage (`Preferences`) in `src/NetworkManager.cpp`**
   - Implement `loadCredentials()`, `saveCredentials()`, `clearCredentials()`, `hasSavedCredentials()` under namespace `"wifi"` using a **local** `Preferences` each time, validating SSID length (`1–32`) and password length (`0` for open or `8–63`).
   - Check `putString()` return values; a worn or full NVS partition reports a short write rather than failing loudly.
   - *Verify:* Credentials persist across a reboot/power cycle.
2. - [ ] **Implement `POST /api/wifi/connect` + non-blocking STA transition**
   - Parse JSON body, call `network.requestConnect(ssid, password)`, and immediately return `200` JSON (never block or reboot in the handler). Return `409` if an attempt is already in flight.
   - In `NetworkManager::loop()`, monitor the 15 s attempt while keeping the AP up: on success save to NVS, start `ESPmDNS` (`ipem-plus.local`) **with `addService("http","tcp",80)`**, print the router IP to Serial, and shut down AP + DNS after the grace period; on failure record a specific `lastError` and stay in AP mode.
   - *Verify:* Test a **wrong password** first (UI shows the error, AP stays up, nothing was written to NVS), then **valid credentials** (UI shows router IP, AP turns off after the grace period, `http://<router-ip>/` and `http://ipem-plus.local/` respond on LAN).
3. - [ ] **Implement boot auto-connect & blackout/disconnect recovery**
   - Fill in the `begin()` credential branch stubbed in Phase 1: 15 s `WIFI_STA` attempt → fallback to AP on failure.
   - Enable `WiFi.setAutoReconnect(true)` in STA mode; in fallback AP mode (when credentials exist), retry STA every 2–3 min only when `WiFi.softAPgetStationNum() == 0`.
   - Restart mDNS after each successful reconnect; the responder does not survive a drop.
   - *Verify:* Reboot with router on → boots into STA. Reboot with router off → falls back to AP, then reconnects automatically once the router returns. Confirm `ipem-plus.local` still resolves after that recovery.
4. - [ ] **Implement credential wipe (`POST /api/wifi/reset` + `User_Button` on `GPIO28`)**
   - `POST /api/wifi/reset`: clear NVS, send `200` JSON first, then call `network.requestReboot(500)`.
   - Poll `User_Button` (`GPIO28`, `LOW` = pressed) in `NetworkManager::loop()`: after a 5 s hold, wipe NVS and reboot **on release**.
   - `clearCredentialsAndReboot()` must not reboot if the wipe failed — coming back still provisioned looks like the reset did nothing.
   - *Verify:* Test both web Reset and the 5 s button hold → board wipes credentials and returns to `IPEM-Plus-XXXX`. Hold the button down through the reboot and confirm it does **not** wipe a second time.
