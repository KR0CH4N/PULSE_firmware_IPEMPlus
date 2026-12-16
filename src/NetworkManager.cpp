
#include <Arduino.h>    // Provides Arduino types such as String, IPAddress, and fixed-width integer types.
#include <DNSServer.h>  // Provides the DNS server used to redirect captive-portal requests.
#include <Preferences.h> // Provides access to ESP32 non-volatile storage for saved Wi-Fi credentials.
#include <WiFi.h>       // Provides Wi-Fi interfaces and types used by the network manager.

#include "NetworkManager.h"

// ============================================================================
// FILE-WIDE IMPLEMENTATION CONVENTIONS
// These apply to every method below and are stated once here instead of being
// repeated in each guide.
// ============================================================================
//
// TIMING: compare elapsed time, never absolute timestamps.
//   Correct: if (millis() - startMs >= durationMs)
//   Wrong:   if (millis() > deadlineMs)
//   millis() is uint32_t and wraps after ~49.7 days. This board is designed to
//   run for months, so the wrong form will eventually stall a deferred reboot,
//   a reset hold, a connect timeout, an AP grace period, or a blackout retry.
//
// ERRORS: every path that returns false first records a short, user-displayable
//   reason in lastError (for example "AP start failed"). The setup page reads it
//   through getLastError(), so Serial.println() alone is not enough. Clear
//   lastError when an operation succeeds.
//
// THREADING: this class has no internal locking. Every method must be called
//   from the single FreeRTOS network task created in main.cpp. getStatus() and
//   getApSSID() return String by value; calling them from another task can tear
//   the heap-allocated buffer.
//
// AP ADDRESS: never hardcode the setup IP outside startAccessPoint(). Every
//   other method, and all of WebPortal, reads it from WiFi.softAPIP() so the DNS
//   answer and the HTTP redirects cannot drift from the configured address.
//
// ============================================================================
// REQUIRED PRIVATE STATE - still to be added to NetworkManager.h
// The guides below reference these fields; none of them exist yet.
// ============================================================================
//   String   lastError;                // Most recent user-displayable failure.
//   String   pendingSSID;              // SSID awaiting a connection attempt.
//   String   pendingPassword;          // Password awaiting a connection attempt.
//   uint32_t pendingTimeoutMs = 0;     // Timeout allowed for the pending attempt.
//   uint32_t connectStartMs = 0;       // millis() when the attempt began.
//   bool     connectPending = false;   // A requestConnect() awaits loop().
//   uint32_t rebootArmedMs = 0;        // millis() when the reboot was armed.
//   uint32_t rebootDelayMs = 0;        // Delay to wait before ESP.restart().
//   bool     rebootArmed = false;      // Whether a deferred reboot is scheduled.
//   uint32_t apShutdownArmedMs = 0;    // millis() when the grace period began.
//   bool     apShutdownArmed = false;  // Whether the AP is due to shut down.
//   uint32_t lastRetryMs = 0;          // millis() of the last blackout retry.
//   bool     scanInFlight = false;     // Whether an async scan has been started.
//
// ============================================================================
// PENDING HEADER CHANGES - decide these before implementing the methods below
// ============================================================================
//   1. getScannedNetworkEncryption() returns bool, which has no spare value for
//      "invalid index". Widen it to int8_t (-1 invalid, 0 open, 1 secure).
//   2. Add getApIP() so WebPortal can build captive-portal redirects without
//      hardcoding an address.
//   3. The four getScannedNetwork*() methods are const and therefore cannot
//      record lastError. Either drop const, or commit to pure sentinel returns
//      (the guides below assume sentinels).
//   4. Make connectToRouter() and scanNetworks() private. Both block for
//      seconds and would stall the web server if called from a route handler.
//   5. Remove the Preferences member. It is meant to be opened and closed around
//      each transaction; a long-lived handle hides its open/closed state and is
//      easy to desync around a deferred reboot. Use a local Preferences inside
//      each of the four credential methods instead.
//   6. Delete apPassword unless a password-protected setup AP is chosen.
//   7. Delete the copy constructor and copy assignment. This class owns a
//      DNSServer and an NVS handle and must not be copied.
// ============================================================================


// Constructor definition: NetworkManager::NetworkManager(uint8_t resetButtonPin)
// Stores the reset-button pin; the other fields use their default member initializers.
NetworkManager::NetworkManager(uint8_t resetButtonPin)
    : resetButtonPin(resetButtonPin){
    // Other fields already use default member initializers from NetworkManager.h.
    // Hardware pin setup and Wi-Fi startup stay in begin().
}

// Guide for NetworkManager::begin(uint32_t stationTimeoutMs) - PHASE 1 SHAPE, IMPLEMENTED.
// Built so far (AP-only startup):
// 1. Disable automatic Wi-Fi credential persistence with WiFi.persistent(false).
// 2. Start the offline access point by calling startAccessPoint().
// 3. Start captive-portal DNS by calling startCaptivePortal().
// 4. Start the first Wi-Fi scan asynchronously; do not wait for completion here.
// 5. Return true only when the required startup steps succeed.
//
// STILL TO ADD IN THIS METHOD - extend it now so Phase 2 is not a rewrite:
// 6. pinMode(resetButtonPin, INPUT_PULLUP) as the first statement. The network
//    task starts before main.cpp configures its own pins, so without this
//    resetButtonRequested() reads a floating pin and can self-trigger a wipe
//    during the first seconds of boot.
// 7. The credential branch, stubbed now so its shape is fixed:
//       if (hasSavedCredentials() && loadCredentials(ssid, password))
//           -> attempt STA using stationTimeoutMs; on success start mDNS, call
//              WiFi.setAutoReconnect(true), and return true WITHOUT raising the
//              AP at all. On failure fall through to the AP path below.
//       else
//           -> the AP path below, which is already implemented.
//    Until Phase 2, leave this as a comment and keep (void)stationTimeoutMs.
// 8. Do not treat a captive-portal DNS failure as fatal. The code below calls
//    WiFi.mode(WIFI_OFF), which leaves the board unreachable by any route except
//    the reset button, over a convenience feature. Record lastError, keep the AP
//    running, and return true; the user can still reach the portal by typing the
//    AP address.
//
// Headers used by this AP-only begin():
// - "NetworkManager.h": declares NetworkManager and its startAccessPoint(),
//   startCaptivePortal(), and startScan() methods.
// - <WiFi.h>: provides WiFi.persistent(); included by NetworkManager.h.
// - <Arduino.h>: provides Serial and Arduino types; included by NetworkManager.h.
// - <DNSServer.h>: provides the DNS member used by startCaptivePortal();
//   included by NetworkManager.h.
// - <Preferences.h> is not needed until credential storage is implemented.
// - <ESPmDNS.h> is not needed until startMDNS() is implemented.

bool NetworkManager::begin(uint32_t stationTimeoutMs)
{
    (void)stationTimeoutMs; // Router connection attempts are implemented in a later phase.
    WiFi.persistent(false); // Disable automatic Wi-Fi credential persistence so the library can manage credentials explicitly.

    // Start the offline access point and captive-portal DNS server.
    if (!startAccessPoint())
    {
        Serial.println("NetworkManager: failed to start access point");
        return false;
    }

    // Start the captive-portal DNS server so setup-device clients can reach the local portal.
    if (!startCaptivePortal())
    {
        Serial.println("NetworkManager: failed to start captive portal DNS");
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_OFF);
        mode = NetworkManagerMode::Idle;
        return false;
    }

    // Start the first Wi-Fi scan asynchronously so the caller does not wait for completion.
    if (!startScan(true))
    {
        // Keep the AP available; a scan can be requested again later.
        Serial.println("NetworkManager: initial Wi-Fi scan did not start");
    }

    return true;
}

// Guide for implementing NetworkManager::loop():
// This method carries the whole state machine. Run these steps in this order on
// every pass. Never block and never wait on a result.
//
// 1. DEFERRED REBOOT. If rebootArmed and millis() - rebootArmedMs >= rebootDelayMs,
//    call ESP.restart(). It does not return, so nothing below runs. Checking it
//    first keeps a scheduled reboot from being delayed by the other steps.
//
// 2. CAPTIVE-PORTAL DNS. While captivePortalStarted, call
//    dnsServer.processNextRequest() exactly once per pass. Do not drain it in a
//    while-loop; one request per 5 ms tick is ample and keeps the pass short.
//
// 3. RESET BUTTON. Poll resetButtonRequested(). On a confirmed hold, call
//    clearCredentials() and requestReboot(). Act on RELEASE, not on the instant
//    the hold time elapses - see that method's guide for why.
//
// 4. PENDING CONNECT. While mode == Connecting, read WiFi.status():
//      - WL_CONNECTED -> saveCredentials(pendingSSID, pendingPassword),
//        startMDNS(), WiFi.setAutoReconnect(true), clear lastError,
//        mode = Station, then arm the AP grace period
//        (apShutdownArmedMs = millis(), apShutdownArmed = true).
//      - millis() - connectStartMs >= pendingTimeoutMs, or a terminal status
//        such as WL_CONNECT_FAILED / WL_NO_SSID_AVAIL -> record a specific
//        lastError ("wrong password", "network not found", "timed out"), clear
//        the pending fields, and set mode = AccessPoint.
//    Keep the AP and the DNS server up for the entire attempt. The browser that
//    submitted the form is still joined to the setup AP and has to be told the
//    outcome either way.
//
// 5. AP GRACE PERIOD. If apShutdownArmed and the grace period has elapsed and
//    isConnected() is still true, call stopCaptivePortal(), shut the AP down with
//    WiFi.softAPdisconnect(true), switch to WIFI_STA, and clear apShutdownArmed.
//    If the connection dropped while the timer ran, disarm it and keep the AP -
//    tearing it down after a failed connection strands the user with no route in.
//
// 6. BLACKOUT RETRY. When mode == AccessPoint and credentials are saved, and
//    WiFi.softAPgetStationNum() == 0, and millis() - lastRetryMs >= the retry
//    interval, load the stored credentials and start another attempt. Never
//    retry while a client is joined to the setup AP; the channel switch would
//    drop them in the middle of setup.
//
// Keep each pass short so the FreeRTOS task yields regularly. No step here may
// call a blocking method - that is what requestConnect() and startScan() exist for.

void NetworkManager::loop(){

}

// Guide for implementing NetworkManager::startCaptivePortal():
// 1. Call dnsServer.setErrorReplyCode(DNSReplyCode::NoError) BEFORE start().
//    The default error reply makes some phones conclude there is no portal.
// 2. Start dnsServer on CaptivePortalDnsPort with "*" as the wildcard hostname.
// 3. Answer every lookup with WiFi.softAPIP(). Do not hardcode an address here;
//    see the AP ADDRESS convention at the top of this file.
// 4. Set captivePortalStarted true only when dnsServer.start() returns true.
// 5. On failure record lastError and return false. begin() keeps the AP up, so
//    the portal stays reachable by typing the address directly.

bool NetworkManager::startCaptivePortal(){
    
}


// Guide for implementing NetworkManager::stopCaptivePortal():
// The return type is void - NetworkManager.h declares "void stopCaptivePortal()".
// A bool definition here does not match the declaration and will not compile.
// 1. If captivePortalStarted is true, call dnsServer.stop().
// 2. Set captivePortalStarted false after stopping the server.
// 3. Must be safe to call when it was never started; do nothing in that case.

void NetworkManager::stopCaptivePortal(){
    
}

// Guide for NetworkManager::startAccessPoint() - IMPLEMENTED.
// Built so far:
// 1. Switch the radio to AP+STA mode so the setup hotspot and station interface can coexist.
// 2. Configure the access point IP, with that address as its gateway and a /24 subnet.
// 3. Read the device MAC address and remove its separators so the suffix contains only hex digits.
// 4. Check that the MAC string has at least four characters before taking its suffix.
// 5. Build the setup SSID from "IPEM-Plus-" and the final four MAC hex digits.
// 6. Start the setup access point using the generated SSID; omit a password for the open AP.
// 7. If a Wi-Fi setup step fails, return false instead of reporting that startup succeeded.
// 8. After the access point starts successfully, set the current mode to AccessPoint and return true.
//
// STILL TO ADD:
//  9. Record lastError on each of the four failure paths. They currently only
//     print to Serial, so getLastError() cannot tell the user what went wrong.
// 10. Settle the setup address. This method configures 192.168.5.1, while the
//     plan document and every captive-portal redirect assumed 192.168.4.1. Pick
//     one; everything downstream then reads WiFi.softAPIP() rather than a literal.
// 11. WiFi.macAddress() is the STATION MAC. The AP interface has a different MAC,
//     so the IPEM-Plus-XXXX suffix will not match the AP MAC seen in a Wi-Fi
//     scanner. Use WiFi.softAPmacAddress() if that matters for labelling.
// 12. WiFi.softAP() without a channel argument lands on channel 1. Consider
//     passing one explicitly on this dual-band part.
// Definition: NetworkManager::startAccessPoint()
bool NetworkManager::startAccessPoint(){

    // switch radio to AP+STA mode so setup hostpot and station interface can coexist
    if(!WiFi.mode(WIFI_AP_STA)){
        Serial.println("NetworkManager: failed to set Wi-Fi mode to AP+STA");
        return false;
    }

    // define AP IP, gateway, and subnet for the setup hotspot
    const IPAddress apIP(192,168,5,1);
    const IPAddress subnet(255, 255, 255, 0);

    // configure the access point IP, gateway, and subnet
    if(!WiFi.softAPConfig(apIP, apIP, subnet)){
        Serial.println("NetworkManager: failed to configure access point IP, gateway, and subnet");
        return false;
    }

    // generate the setup SSID from the device MAC address
    String macAddress = WiFi.macAddress();
    macAddress.replace(":", "");

    // check that the MAC string has at least four characters before taking its suffix
    if(macAddress.length() < 4){
        Serial.println("NetworkManager: MAC address too short to generate SSID suffix");
        return false;
    }

     apSSID = "IPEM-Plus-"; 
    apSSID += macAddress.substring(macAddress.length() - 4);
        
    if (!WiFi.softAP(apSSID.c_str())){
        return false;
    }
    
    mode = NetworkManagerMode::AccessPoint;
    return true;
}

// Guide for implementing NetworkManager::connectToRouter(const String &, const String &, uint32_t):
// INTERNAL - make this private (PENDING HEADER CHANGES note 4). It blocks for up
// to timeoutMs and would stall the web server if called from a route handler.
// 1. Select station mode and start a connection using the supplied credentials.
// 2. Wait only up to timeoutMs for the result. Poll WiFi.status() and yield with
//    vTaskDelay() between reads rather than spinning.
// 3. On success set mode = Station, clear lastError, and return true.
// 4. On failure record a specific lastError and return false.
// 5. Only begin() should call this, for the boot-time attempt where blocking is
//    acceptable because no server is running yet. Everything else uses
//    requestConnect().

// Guide for implementing NetworkManager::requestConnect(const String &, const String &, uint32_t):
// 1. Reject the request while mode == Connecting or connectPending is true. Do
//    not replace an attempt that is already in flight.
// 2. Validate the SSID (1-32 characters) and the password (0 for an open
//    network, otherwise 8-63). Record lastError and return false if invalid.
// 3. DO NOT SAVE THE CREDENTIALS HERE. Saving happens in loop() only after
//    WL_CONNECTED. Writing first would persist a mistyped password and make the
//    next boot fail into AP mode with no indication why.
// 4. Store ssid, password and timeout in the pending fields, set
//    connectStartMs = millis(), set mode = Connecting, and return true.
// 5. Return immediately. loop() advances the attempt while the AP stays up, so
//    the browser keeps its connection and can be shown the result.

// Guide for implementing NetworkManager::requestReboot(uint32_t delayMs):
// 1. Store rebootArmedMs = millis() and rebootDelayMs = delayMs, then set
//    rebootArmed = true.
// 2. Return immediately so the caller can finish sending its HTTP response.
// 3. loop() calls ESP.restart() once millis() - rebootArmedMs >= rebootDelayMs.
//    Store the start time, not an absolute deadline - see the TIMING convention.
// 4. Keep the 500 ms default no shorter; WebServer needs it to flush the
//    response before the radio goes down.

// Guide for implementing NetworkManager::disconnect():
// 1. Call WiFi.setAutoReconnect(false) FIRST. Otherwise the driver reconnects
//    immediately and silently undoes the disconnect that was just requested.
// 2. Call stopMDNS(); the address it advertises is about to become invalid.
// 3. Disconnect the station interface with WiFi.disconnect().
// 4. Set mode to AccessPoint if the AP is still active, otherwise to Idle.
// 5. Return whether the disconnect call succeeded.

// Guide for implementing NetworkManager::loadCredentials(String &ssid, String &password):
// 1. Open a LOCAL Preferences object on namespace "wifi" read-only, not the
//    long-lived member (PENDING HEADER CHANGES note 5).
// 2. Read "ssid" and "password" into the output parameters.
// 3. Always close Preferences before returning, including on failure paths.
// 4. Return true only when the SSID is non-empty and at most 32 characters.
// 5. Leave both outputs untouched when returning false, so a caller that
//    ignores the return value does not act on half-populated strings.

// Guide for implementing NetworkManager::saveCredentials(const String &ssid, const String &password):
// 1. Validate first: SSID 1-32 characters, password 0 (open) or 8-63. Record
//    lastError and return false without touching NVS if either is out of range.
// 2. Open a local Preferences on namespace "wifi" read-write.
// 3. Write both values and check each putString() return against the expected
//    length. A full or worn NVS partition reports a short write rather than
//    throwing, and silently losing the password here means the next boot cannot
//    reconnect.
// 4. Close Preferences and return whether both writes succeeded.
// 5. Called from loop() after WL_CONNECTED only - never from a route handler and
//    never before the credentials have been proven to work.

// Guide for implementing NetworkManager::clearCredentials():
// 1. Open a local Preferences on namespace "wifi" read-write.
// 2. Call clear() to remove the whole namespace. That also drops any key left
//    behind by an earlier firmware revision, which removing "ssid" and
//    "password" individually would not.
// 3. Close Preferences and return the result of clear().
// 4. Do not reboot here. The caller decides, through requestReboot().

// Guide for implementing NetworkManager::hasSavedCredentials():
// 1. Open a local Preferences on namespace "wifi" read-only.
// 2. Read "ssid" and close Preferences immediately.
// 3. Return true only when it is non-empty and at most 32 characters.
// 4. Do not require a password; an open network legitimately has none, so
//    checking for one would reject valid saved credentials.

// Guide for implementing NetworkManager::startMDNS():
// 1. Return false unless the station interface is connected. There is no address
//    to advertise otherwise.
// 2. Call MDNS.begin("ipem-plus"). Record lastError and return false on failure.
// 3. Call MDNS.addService("http", "tcp", 80). Without it the hostname resolves
//    but nothing advertises the web server, and some clients will not find it.
// 4. Set mdnsStarted true only on success and return the result.
// 5. Restart mDNS after any reconnect; the responder does not survive a drop,
//    so ipem-plus.local goes dead after a router blackout unless loop() redoes this.
// 6. Requires #include <ESPmDNS.h> at the top of this file.

// Guide for implementing NetworkManager::stopMDNS():
// 1. If mdnsStarted is true, call MDNS.end().
// 2. Set mdnsStarted false after stopping the service.
// 3. Must be safe to call when it was never started; do nothing in that case.

// Guide for implementing NetworkManager::scanNetworks(bool showHidden):
// INTERNAL - make this private (PENDING HEADER CHANGES note 4). A synchronous
// dual-band scan blocks for several seconds and would stall the web server.
// 1. Return WiFi.scanNetworks(false, showHidden) directly.
// 2. There are no existing callers; startScan() + getScanCount() replaces it.

// Guide for implementing NetworkManager::startScan(bool showHidden):
// 1. Call clearScanResults() first if a previous scan's results are still held,
//    otherwise the new scan is refused.
// 2. Call WiFi.scanNetworks(true, showHidden). Async mode returns immediately.
// 3. A return of WIFI_SCAN_RUNNING (-1) means the scan was ACCEPTED.
//    WIFI_SCAN_FAILED (-2) is the only failure.
//    DO NOT write "return WiFi.scanNetworks(...) >= 0". That is always false on
//    success and makes begin() log a scan failure on every boot while the scan
//    is in fact running.
// 4. Set scanInFlight = true on acceptance and return true. On WIFI_SCAN_FAILED
//    record lastError and return false.
// 5. On ESP32-C5 a scan covers both 2.4 GHz and 5 GHz and takes noticeably
//    longer than a single-band scan. That is exactly why this must stay async.

// Guide for implementing NetworkManager::getScanCount() const:
// 1. Return WiFi.scanComplete() unchanged, so callers can tell the three cases
//    apart: >= 0 is a finished count, -1 (WIFI_SCAN_RUNNING) is still running,
//    -2 (WIFI_SCAN_FAILED) is a failure.
// 2. Do not clamp negatives to 0. WebPortal needs -1 to answer the scan route
//    with 202 {"scanning":true} instead of an empty result list.

// Guide for implementing NetworkManager::clearScanResults():
// 1. Call WiFi.scanDelete() to free the stored results.
// 2. Set scanInFlight = false.
// 3. Call this once WebPortal has serialised a completed scan. Results live on
//    the heap, and a board left polling the scan route without freeing them will
//    fragment memory over time.

// Guide for implementing NetworkManager::getScannedNetworkSSID(uint16_t index) const:
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return an empty String when n < 0 or index >= (uint16_t)n.
// 3. This method is const and cannot record lastError. Note that an empty SSID
//    is also legitimate for a hidden network, so it is not an unambiguous error
//    signal - callers must check getScanCount() before indexing.

// Guide for implementing NetworkManager::getScannedNetworkRSSI(uint16_t index) const:
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return WiFi.RSSI(index) for a valid index.
// 3. Return 0 for an invalid index. 0 dBm is not physically reachable here, so
//    it reads as "no data" without colliding with a real measurement.

// Guide for implementing NetworkManager::getScannedNetworkEncryption(uint16_t index) const:
// FIRST widen the return type in NetworkManager.h to int8_t. As declared it
// returns bool, which has only two values and both are meaningful, so an invalid
// index cannot be reported at all (PENDING HEADER CHANGES note 1).
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return -1 for an invalid index.
// 3. Return 0 when WiFi.encryptionType(index) == WIFI_AUTH_OPEN, otherwise 1.
// 4. Never report "open" for an invalid index. The setup page would offer a
//    password-free join to a network that was never scanned.

// Guide for implementing NetworkManager::getScannedNetworkChannel(uint16_t index) const:
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return WiFi.channel(index) for a valid index.
// 3. Return 0 for an invalid index. There is no channel 0, so it is an
//    unambiguous sentinel.

// Guide for implementing NetworkManager::getApSSID() const:
// 1. Return the apSSID member stored when startAccessPoint() raised the AP.
// 2. Keep returning it after the AP has been shut down, so the setup page can
//    still tell the user which hotspot to rejoin if a connection later fails.

// Guide for implementing NetworkManager::getLastError() const:
// 1. Return the lastError member (REQUIRED PRIVATE STATE, above).
// 2. Keep the text short and user-facing. WebPortal puts it straight into the
//    status JSON and the setup page displays it verbatim.
// 3. WebPortal has to JSON-escape it, so avoid quotes and backslashes in the
//    messages recorded elsewhere in this file.

// Guide for implementing NetworkManager::isConnected() const:
// 1. Return WiFi.status() == WL_CONNECTED.
// 2. Read the driver, not the mode member. The two drift during an auto-reconnect
//    and this method is the authoritative one.

// Guide for implementing NetworkManager::isAccessPointActive() const:
// 1. Read WiFi.getMode() and return true when it includes the AP bit, that is
//    WIFI_AP or WIFI_AP_STA.
// 2. Do not infer this from the mode member. The AP stays up throughout a
//    Connecting attempt, and also after mode has moved to Station but before the
//    grace period has torn it down.

// Guide for implementing NetworkManager::getStatus() const:
// 1. Reconcile mode with the driver before reporting it. If mode is Station but
//    isConnected() is false, report AccessPoint, or Connecting when an attempt is
//    pending. Reporting a stale Station makes the setup page claim a connection
//    the board has already lost.
// 2. In AP_STA both interfaces are up, so choose the reported one deliberately:
//      - Station or Connecting -> WiFi.SSID() and WiFi.localIP()
//      - AccessPoint or Idle   -> apSSID and WiFi.softAPIP()
// 3. Set rssi = WiFi.RSSI() only when connected. Use 0 otherwise; it is not a
//    reachable real value, so the UI can tell it apart from a weak signal.
// 4. WebPortal also needs the AP address while in Station mode, to build captive
//    redirects, and this snapshot cannot carry both. Add getApIP() for that
//    (PENDING HEADER CHANGES note 2).

// Guide for implementing NetworkManager::clearCredentialsAndReboot():
// 1. Call clearCredentials(). If it fails, record lastError and return WITHOUT
//    rebooting. Rebooting after a failed wipe brings the board back still
//    provisioned, which looks like the reset silently did nothing.
// 2. Call requestReboot(500) so the caller can finish its HTTP response.
// 3. Do not call ESP.restart() here. loop() owns the restart.

// Guide for implementing NetworkManager::resetButtonRequested():
// 1. begin() must already have run pinMode(resetButtonPin, INPUT_PULLUP). This
//    method does not configure the pin.
// 2. Read the pin as active-low: LOW means pressed.
// 3. On a new press, set resetButtonPressedMs = millis() and
//    resetButtonWasPressed = true.
// 4. While it stays held, confirm the hold once
//    millis() - resetButtonPressedMs >= ResetHoldMs. See the TIMING convention.
// 5. Report the request on RELEASE after a confirmed hold, not at the instant the
//    5 s elapses. A button still held through the reboot would otherwise
//    re-trigger the wipe on the next boot, in a loop.
// 6. Clear resetButtonWasPressed on release whether or not the hold qualified, so
//    a short press does not leave a stale timestamp behind.
// 7. Return true exactly once per qualifying press. loop() performs the
//    credential clearing and schedules the reboot.
