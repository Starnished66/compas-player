#ifndef USB_MODE_CONTROL_H
#define USB_MODE_CONTROL_H

#include <stdbool.h>

/* The three USB device (gadget) modes supported by the hardware:
 * Storage (mass storage), DAC (USB Audio Class 2), and ADB. */
typedef enum {
    USB_MODE_STORAGE = 0,
    USB_MODE_DAC,
    USB_MODE_ADB,
} usb_mode_t;

/* Switches the USB gadget to `mode`. Tears down existing gadget configuration
 * before setting up the target mode. Blocking operation; call off the UI thread.
 *
 * Returns true only if the mode was applied and verified bound to the UDC. */
bool usb_mode_control_apply(usb_mode_t mode);
/* Reports lease rejection separately so automatic Storage binding can retry. */
bool usb_mode_control_apply_with_status(usb_mode_t mode, bool * storage_busy);

/* Reconcile a durable R1 DAC Type-C/charger lease after process restart.
 * Call once during startup before the first charge_limiter_poll(). */
bool usb_mode_control_reconcile_dac_session(void);
/* R1: hold the DAC Type-C Sink role and charging preference with no DAC
 * gadget bound, so a host that needs Sink before it connects (an iPhone) can
 * enumerate. Gadget changes keep a held policy. Releasing restores it unless
 * a DAC gadget may still be bound, whose session then restores it. Blocking;
 * call off the UI thread. No-op on other boards. */
bool usb_mode_control_hold_dac_policy(bool hold);
/* Set the DAC charging preference before startup reconciliation, or apply it
 * immediately to an owned R1 DAC session. Returns false without changing the
 * requested preference if the charger transition cannot be verified. */
bool usb_mode_control_set_dac_charging_disabled(bool disabled);

/* Excludes USB mode changes while a worker owns SD write access. On target,
 * an idle bound Storage gadget is temporarily unbound and restored by the
 * final matching end call. Begin/end may block and must run off the UI thread.
 * Calls are reference-counted; every successful begin needs one end. */
bool usb_mode_control_storage_write_begin(void);
void usb_mode_control_storage_write_end(void);
bool usb_mode_control_storage_write_active(void);

/* Inspects live configfs/sysfs gadget state to determine which mode is
 * ACTUALLY active right now, independent of whatever was last persisted to
 * settings -- current_settings.usb_mode is just a UI hint for which row to
 * pre-select (see settings.h's own comment: it deliberately isn't
 * re-applied to hardware on startup), so it can silently drift from
 * reality (a fresh boot, a switch made outside this app, or the corruption
 * usb_mode_control_apply() now defends against). Returns true and sets
 * *out_mode only when a gadget is unambiguously bound with its expected
 * function linked; returns false (leaving *out_mode untouched) if nothing
 * is clearly active, so callers can fall back to the persisted preference
 * rather than guessing. */
bool usb_mode_control_detect_current(usb_mode_t * out_mode);

/* Read-only host-enumeration check: true only for a live Storage gadget whose
 * bound controller reports exactly "configured" in /sys/class/udc/<name>/state.
 * Binding or cable power alone is insufficient. Missing/unreadable state,
 * invalid controller names, and DAC/ADB modes return false; no legacy fallback. */
bool usb_mode_control_storage_host_configured(void);
/* Only rebind an absent gadget, Storage with no enumeration in progress, or
 * Storage still exporting a card that has since been swapped. */
bool usb_mode_control_storage_can_rebind(void);
/* Conservative write guard: suspended or unknown bound Storage is also busy. */
bool usb_mode_control_storage_write_blocked(void);

/* Best-effort physical USB-power/cable presence. Used only to detect a new
 * connection and (re)bind the default Storage gadget; it does not claim to
 * distinguish a PC host from a charge-only adapter. */
bool usb_mode_control_cable_connected(void);

/* A bound controller has enumerated with a data host, not merely VBUS. */
bool usb_mode_control_host_connected(void);

#endif /* USB_MODE_CONTROL_H */
