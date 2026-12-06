#pragma once

#include <stdbool.h>

// Joins the Wi-Fi network named in secrets.h and keeps reconnecting.
// Returns false, without starting Wi-Fi, if secrets.h was never filled in.
bool net_start(void);
