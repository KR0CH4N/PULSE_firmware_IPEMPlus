// header file for the NetworkManager class, which manages Wi-Fi connections, access points, and credential storage on an ESP32 device.

#pragma once // Prevents this header from being included more than once in one compilation unit.

#include <Arduino.h>    // Provides Arduino types such as String, IPAddress, and fixed-width integer types.
#include <DNSServer.h>  // Provides the DNS server used to redirect captive-portal requests.
#include <WiFi.h>       // Provides Wi-Fi interfaces and types used by the network manager.

// Describes the current high-level Wi-Fi operating state reported by NetworkManager.
enum class NetworkManagerMode : uint8_t // Uses a compact byte-sized enum with scoped enumerator names.
{ // Begins the list of possible network operating states.
    Idle,       // No active network operation has been started yet.
    AccessPoint, // The device is serving its Wi-Fi setup access point.
    Connecting, // The device is attempting to join a Wi-Fi router.
    Station     // The device is connected to a Wi-Fi router as a station.
}; // Ends the network mode enumeration.

// Groups the current connection mode and network details into one return value.
struct NetworkManagerStatus // Defines the status snapshot returned by getStatus().
{ // Begins the fields contained in the status snapshot.
    NetworkManagerMode mode = NetworkManagerMode::Idle; // Current operating state; starts as idle.
    String ssid; // SSID associated with the current connection, when available.
    IPAddress ip; // IP address currently assigned to the device.
    int32_t rssi = 0; // Received signal strength in dBm when connected to a router.
}; // Ends the network status structure.

// Coordinates Wi-Fi access-point and router connections, credential storage, and recovery actions.
class NetworkManager // Declares the class that owns the network-management state and helpers.
{ // Begins the class declaration.
  public: // Exposes operations that application code may call.
    explicit NetworkManager(uint8_t resetButtonPin); // Creates the manager and selects the credential-reset button GPIO.
    NetworkManager(const NetworkManager &) = delete; // Prevents copying the owned DNS and Wi-Fi state.
    NetworkManager &operator=(const NetworkManager &) = delete; // Prevents assigning owned DNS and Wi-Fi state.

    bool begin(uint32_t stationTimeoutMs = 15000); // Initializes networking and allows this long for a saved-router connection attempt.
    void loop(); // Advances pending network work, such as scans, connection requests, DNS, and reset handling.

    bool startAccessPoint(); // Starts the device's setup Wi-Fi access point.
    bool requestConnect(const String &ssid, const String &password, uint32_t timeoutMs = 15000); // On false, getStatus().mode distinguishes an active attempt.
    void requestReboot(uint32_t delayMs = 500); // Schedules a reboot after the specified delay so a response can be sent first.
    bool disconnect(); // Disconnects the station interface from its current router.

    bool loadCredentials(String &ssid, String &password); // Loads saved router credentials into the output strings.
    bool saveCredentials(const String &ssid, const String &password); // Stores the supplied router credentials in non-volatile storage.
    bool clearCredentials(); // Removes saved router credentials from non-volatile storage.
    bool hasSavedCredentials(); // Reports whether usable router credentials are stored.

    bool startCaptivePortal(); // Starts DNS responses that direct setup-device clients to the local portal.
    void stopCaptivePortal(); // Stops the captive-portal DNS server if it is running.
    bool startMDNS(); // Starts the local mDNS hostname service for access on the LAN.
    void stopMDNS(); // Stops the local mDNS hostname service if it is running.

    bool startScan(bool showHidden = false); // Starts a Wi-Fi scan asynchronously so the caller does not wait for completion.
    int16_t getScanCount() const; // Returns the current scan count or the Wi-Fi API's scan-in-progress/error status.
    void clearScanResults(); // Releases stored results from the most recent Wi-Fi scan.
    String getScannedNetworkSSID(uint16_t index) const; // Returns the SSID at the specified scan-result index.
    int32_t getScannedNetworkRSSI(uint16_t index) const; // Returns the signal strength for the specified scan result.
    int8_t getScannedNetworkEncryption(uint16_t index) const; // Returns -1 for invalid, 0 for open, and 1 for secured.
    uint8_t getScannedNetworkChannel(uint16_t index) const; // Returns the Wi-Fi channel for the specified scan result.

    String getApSSID() const; // Returns the SSID advertised by this device's setup access point.
    IPAddress getApIP() const; // Returns the current setup access-point IP address.
    String getLastError() const; // Returns the most recently recorded network-operation error.

    bool isConnected() const; // Reports whether the station interface is connected to a router.
    bool isAccessPointActive() const; // Reports whether this device's setup access point is running.
    NetworkManagerStatus getStatus() const; // Returns a snapshot of mode, SSID, IP address, and signal strength.

    void clearCredentialsAndReboot(); // Erases saved credentials and restarts the device.
    bool resetButtonRequested(); // Reports whether the configured reset button has met its hold-time condition.

  private: // Keeps implementation details inaccessible to application code.
    static constexpr uint32_t ResetHoldMs = 5000; // Requires the reset button to be held for five seconds.
    static constexpr uint32_t CaptivePortalDnsPort = 53; // Uses the standard DNS port for captive-portal responses.
    static constexpr uint32_t StationLossGraceMs = 30000; // Waits for short router outages before restoring setup AP.

    uint8_t resetButtonPin; // GPIO number used to request a credential reset.
    uint32_t resetButtonPressedMs = 0; // Millisecond timestamp when the current button press began.
    bool resetButtonWasPressed = false; // Tracks whether a button press is currently being timed.
    bool resetButtonHoldQualified = false; // Tracks whether the current press reached the reset hold duration.
    bool stationLost = false; // Tracks a pending sustained station-loss recovery.
    uint32_t stationLostMs = 0; // Millisecond timestamp when station loss was first observed.
    bool captivePortalStarted = false; // Tracks whether the captive-portal DNS server has started.
    bool mdnsStarted = false; // Tracks whether the mDNS service has started.

    String lastError; // Most recent user-displayable failure reason, returned by getLastError().

    String pendingSSID; // SSID awaiting the connection attempt queued by requestConnect().
    String pendingPassword; // Password awaiting the connection attempt queued by requestConnect().
    uint32_t pendingTimeoutMs = 0; // Timeout allowed for the pending connection attempt.
    uint32_t connectStartMs = 0; // Millisecond timestamp when the current attempt began.
    bool connectPending = false; // Tracks whether a queued connection attempt awaits loop().
    bool connectSawDisconnected = false; // Prevents a prior connection from satisfying a new attempt.

    uint32_t rebootArmedMs = 0; // Millisecond timestamp when the deferred reboot was armed.
    uint32_t rebootDelayMs = 0; // Delay to wait before calling ESP.restart().
    bool rebootArmed = false; // Tracks whether a deferred reboot is scheduled.

    uint32_t apShutdownArmedMs = 0; // Millisecond timestamp when the access-point grace period began.
    bool apShutdownArmed = false; // Tracks whether the access point is due to shut down.

    uint32_t lastRetryMs = 0; // Millisecond timestamp of the last blackout station retry.

    DNSServer dnsServer; // Handles DNS queries while clients use the setup access point.
    NetworkManagerMode mode = NetworkManagerMode::Idle; // Stores the manager's current high-level network state.

    bool connectToRouter(const String &ssid, const String &password, uint32_t timeoutMs); // Blocking helper reserved for boot-time connection.

    String apSSID; // Stores the SSID currently assigned to the setup access point.
    String apPassword; // Stores a password if a protected setup access point is selected.
}; // Ends the NetworkManager class declaration.

