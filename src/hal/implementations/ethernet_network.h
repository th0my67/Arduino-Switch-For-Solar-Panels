#ifndef ETHERNET_NETWORK_H
#define ETHERNET_NETWORK_H

#if ETHERNET_ENABLED

#include "hal/interfaces/i_network_interface.h"
#include <Ethernet.h>

// Optional static IP configuration. When useStaticIp is true the shield is
// configured with a fixed address instead of DHCP.
struct EthernetStaticConfig {
    bool useStaticIp = false;
    uint8_t ip[4]      = {0, 0, 0, 0};
    uint8_t dns[4]     = {0, 0, 0, 0};
    uint8_t gateway[4] = {0, 0, 0, 0};
    uint8_t subnet[4]  = {255, 255, 255, 0};
};

// Ethernet shield implementation (MKR ETH Shield on SPI). Only compiled
// when ETHERNET_ENABLED is set (see platformio.ini).
// When useStaticMac is false the MAC is derived from the SAMD21 unique
// serial number, so DHCP needs no manual configuration.
class EthernetNetwork : public INetworkInterface {
public:
    EthernetNetwork(bool useStaticMac, const uint8_t mac[6],
                    bool useStaticIp,
                    const uint8_t ip[4], const uint8_t dns[4],
                    const uint8_t gateway[4], const uint8_t subnet[4],
                    uint32_t dhcpTimeoutMs = 10000);

    bool connect() override;      // DHCP or static, per useStaticIp
    bool isConnected() const override;
    void disconnect() override;   // marks the link unconfigured: the next
                                  // connect() re-runs begin() (fresh DHCP lease)
    void poll() override;         // DHCP lease renewal (Ethernet.maintain)
    Client* createClient() override { return &client_; }
    const char* getConnectionType() const override { return "Ethernet"; }
    int getSignalQuality() const override { return -1; }

private:
    uint8_t mac_[6];
    EthernetStaticConfig staticConfig_;
    uint32_t dhcpTimeoutMs_;
    bool configured_ = false;
    EthernetClient client_;
};

#endif // ETHERNET_ENABLED
#endif
