#pragma once

#include <stdbool.h>

// Starts the configured network transport (W5500 SPI Ethernet or Wi-Fi,
// selected at compile time by CONFIG_IPUSB_NET_ETH / CONFIG_IPUSB_NET_WIFI).
// Returns false if the transport cannot be started (e.g. secrets.h is unset
// in a Wi-Fi build).
bool net_start(void);
