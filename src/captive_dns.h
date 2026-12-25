// Captive portal DNS server of the setup access point.
#pragma once

#include <stdint.h>

// Answers every name with addr (IPv4, network byte order), so that a phone joining the access
// point notices the portal and opens the configuration page.
void captive_dns_start(uint32_t addr);
