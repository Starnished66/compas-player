#pragma once

/* Log of the USB DAC bridge threads, which only run on the player. */

#if defined(HOST_BUILD)
#define BRIDGE_LOG(...) ((void) 0)
#else
void bridge_log(const char * fmt, ...);
#define BRIDGE_LOG(...) bridge_log(__VA_ARGS__)
#endif
