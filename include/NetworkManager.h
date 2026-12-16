#pragma once

#include <Arduino.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <WiFi.h>

enum class NetworkManagerMode : uint8_t
{
    Idle,
    AccessPoint,
    Connecting,
    Station
};

struct NetworkManagerStatus
{
    NetworkManagerMode mode = NetworkManagerMode::Idle;
    String ssid;
    IPAddress ip;
    int32_t rssi = 0;
};

class NetworkManager
{
  public:
    explicit NetworkManager(uint8_t resetButtonPin = 28);

    bool begin(uint32_t stationTimeoutMs = 15000);
    void loop();

    bool startAccessPoint();
    bool connectToRouter(const String &ssid, const String &password, uint32_t timeoutMs = 15000);
    bool disconnect();

    bool loadCredentials(String &ssid, String &password);
    bool saveCredentials(const String &ssid, const String &password);
    bool clearCredentials();
    bool hasSavedCredentials();

    bool startCaptivePortal();
    void stopCaptivePortal();
    bool startMDNS();
    void stopMDNS();

    int16_t scanNetworks(bool showHidden = false);
    String getScannedNetworkSSID(uint16_t index) const;
    int32_t getScannedNetworkRSSI(uint16_t index) const;
    bool getScannedNetworkEncryption(uint16_t index) const;

    bool isConnected() const;
    bool isAccessPointActive() const;
    NetworkManagerStatus getStatus() const;

    void clearCredentialsAndReboot();
    bool resetButtonRequested();

  private:
    static constexpr uint32_t ResetHoldMs = 5000;
    static constexpr uint32_t CaptivePortalDnsPort = 53;

    uint8_t resetButtonPin;
    uint32_t resetButtonPressedMs = 0;
    bool resetButtonWasPressed = false;
    bool captivePortalStarted = false;
    bool mdnsStarted = false;

    DNSServer dnsServer;
    Preferences preferences;
    NetworkManagerMode mode = NetworkManagerMode::Idle;

    String apSSID;
    String apPassword;
};

