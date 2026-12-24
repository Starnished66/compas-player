#ifndef WIFI_DHCP_H
#define WIFI_DHCP_H

/* Single wlan0 DHCP worker attached to wpa_supplicant's control socket
 * (auto-reattaches across restarts): starts udhcpc on association and stops
 * it (clearing the IP) on disconnect. start() is idempotent after wifi_on.sh;
 * stop() blocks joining the worker and killing udhcpc, so call off UI thread. */
void wifi_dhcp_start(void);
void wifi_dhcp_stop(void);

#endif /* WIFI_DHCP_H */
