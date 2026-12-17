// Over-the-air update with the ArduinoOTA protocol (PlatformIO "espota", Arduino IDE).
#pragma once

// Start the mDNS announcement and the OTA listener on UDP 3232 (call once the network
// stack is initialised). Uploads are refused until an OTA password is configured.
void ota_start(void);
