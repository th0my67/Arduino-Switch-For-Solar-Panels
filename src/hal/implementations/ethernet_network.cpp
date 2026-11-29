#include "hal/implementations/ethernet_network.h"

#if ETHERNET_ENABLED

#include <cstring>
#include "utils/logging.h"

namespace {

// The SAMD21 stores a 128-bit unique serial number in flash at 0x0080A00C.
// Derive a locally-administered unicast MAC from its last 48 bits, so every
// board gets a stable, distinct MAC without any manual configuration.
void deriveMacFromSerial(uint8_t mac[6]) {
    const volatile uint32_t* serial =
        reinterpret_cast<const volatile uint32_t*>(0x0080A00C);
    uint8_t buf[16];
    for (int i = 0; i < 4; i++) {
        const uint32_t v = serial[i];
        buf[i * 4 + 0] = static_cast<uint8_t>(v);
        buf[i * 4 + 1] = static_cast<uint8_t>(v >> 8);
        buf[i * 4 + 2] = static_cast<uint8_t>(v >> 16);
        buf[i * 4 + 3] = static_cast<uint8_t>(v >> 24);
    }
    mac[0] = (buf[10] & 0xFC) | 0x02; // locally administered, unicast
    mac[1] = buf[11];
    mac[2] = buf[12];
    mac[3] = buf[13];
    mac[4] = buf[14];
    mac[5] = buf[15];
}

} // namespace

EthernetNetwork::EthernetNetwork(bool useStaticMac, const uint8_t mac[6],
                                 bool useStaticIp,
                                 const uint8_t ip[4], const uint8_t dns[4],
                                 const uint8_t gateway[4],
                                 const uint8_t subnet[4],
                                 uint32_t dhcpTimeoutMs)
    : dhcpTimeoutMs_(dhcpTimeoutMs) {
    if (useStaticMac) {
        memcpy(mac_, mac, sizeof(mac_));
    } else {
        deriveMacFromSerial(mac_);
    }
    staticConfig_.useStaticIp = useStaticIp;
    memcpy(staticConfig_.ip, ip, sizeof(staticConfig_.ip));
    memcpy(staticConfig_.dns, dns, sizeof(staticConfig_.dns));
    memcpy(staticConfig_.gateway, gateway, sizeof(staticConfig_.gateway));
    memcpy(staticConfig_.subnet, subnet, sizeof(staticConfig_.subnet));
}

bool EthernetNetwork::connect() {
    if (isConnected()) return true;

    // NOTE: the Ethernet library initializes the W5500 lazily inside
    // begin(); hardwareStatus() is only meaningful AFTER a begin() call
    // (before that the chip id is still 0 and it always reports
    // EthernetNoHardware, even with the shield mounted).
    if (staticConfig_.useStaticIp) {
        // Static: begin() returns void; the address is applied immediately.
        Ethernet.begin(mac_,
                       IPAddress(staticConfig_.ip),
                       IPAddress(staticConfig_.dns),
                       IPAddress(staticConfig_.gateway),
                       IPAddress(staticConfig_.subnet));
        if (Ethernet.hardwareStatus() == EthernetNoHardware) {
            LOG_ERROR("ETH", "no shield detected");
            configured_ = false;
            return false;
        }
        configured_ = true;
        LOG_VALUE("ETH", "static ip=", Ethernet.localIP());
        return true;
    }

    // DHCP: begin(mac, timeout) returns 0 on lease failure AND when no
    // shield is present (W5100.init() fails inside begin()).
    if (Ethernet.begin(mac_, dhcpTimeoutMs_) == 0) {
        configured_ = false;
        if (Ethernet.hardwareStatus() == EthernetNoHardware) {
            LOG_ERROR("ETH", "no shield detected");
        } else {
            LOG_ERROR("ETH", "DHCP lease failed");
        }
        return false;
    }
    configured_ = true;
    LOG_VALUE("ETH", "hwStatus=", (int)Ethernet.hardwareStatus());
    LOG_VALUE("ETH", "link=", (int)Ethernet.linkStatus());
    LOG_VALUE("ETH", "DHCP ok, ip=", Ethernet.localIP());
    LOG_VALUE("ETH", "dns=", Ethernet.dnsServerIP());
    return true;
}

bool EthernetNetwork::isConnected() const {
    return configured_ && Ethernet.linkStatus() == LinkON;
}

void EthernetNetwork::disconnect() {
    client_.stop();
    // Mark unconfigured so the next connect() re-runs Ethernet.begin() and
    // obtains a fresh DHCP lease (the lease may have expired while the
    // board slept). The W5500 itself has no power-down pin on the MKR ETH
    // shield: it stays powered, only the link state is dropped.
    configured_ = false;
}

void EthernetNetwork::poll() {
    // Renew the DHCP lease while the link is up. Must be called regularly
    // (once per loop iteration), not just at connect time.
    if (configured_) {
        Ethernet.maintain();
    }
}

#endif // ETHERNET_ENABLED
