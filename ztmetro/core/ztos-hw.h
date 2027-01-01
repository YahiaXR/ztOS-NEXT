/* ztos-hw.h: where this phone's battery, backlight and GPU are, for the apps
 * that read them directly (Settings, Power, the hardware test). ztOSIAL says
 * (Power1.CapacityNode, Display1.Node, Perf1.GpuDevfreq), asked once; without
 * ztos-iald, fall back to the Infinix Hot 11 (X662) mainline sysfs paths.
 *
 *	char path[256];
 *	snprintf(path, sizeof(path), "%s/capacity", hw_battery());
 *
 * Header only: each app that includes it gets its own copy. */
#ifndef ZTOS_HW_H
#define ZTOS_HW_H

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#ifdef HAVE_ZTOS_IAL
#include <ztos-ial.h>
#endif

#define HW_X662_BATTERY		"/sys/class/power_supply/mt6358-battery"
#define HW_X662_CHARGER		"/sys/class/power_supply/rt9471-5-0053"
#define HW_X662_BACKLIGHT	"/sys/class/backlight/backlight"
#define HW_X662_GPU		"/sys/class/devfreq/13040000.gpu"

/* a property naming a node, or the X662 default; `parent` drops the last component
 * (CapacityNode is the capacity file, the battery is its folder) */
static inline const char *hw_node(char *cache, size_t size, bool *asked, const char *interface,
				  const char *property, bool parent, const char *fallback)
{
	if (!*asked) {
		*asked = true;
		cache[0] = 0;
#ifdef HAVE_ZTOS_IAL
		if (ztos_ial_get_string(NULL, interface, property, cache, size) < 0)
			cache[0] = 0;
		if (parent && cache[0]) {
			char *slash = strrchr(cache, '/');
			if (slash)
				*slash = 0;
		}
#else
		(void)interface; (void)property; (void)parent;
#endif
		if (!cache[0])
			snprintf(cache, size, "%s", fallback);
	}
	return cache;
}

static inline const char *hw_battery(void)
{
	static char path[192];
	static bool asked;
	return hw_node(path, sizeof(path), &asked, "Power1", "CapacityNode", true, HW_X662_BATTERY);
}

static inline const char *hw_backlight(void)
{
	static char path[192];
	static bool asked;
	return hw_node(path, sizeof(path), &asked, "Display1", "Node", false, HW_X662_BACKLIGHT);
}

static inline const char *hw_gpu(void)
{
	static char path[192];
	static bool asked;
	return hw_node(path, sizeof(path), &asked, "Perf1", "GpuDevfreq", false, HW_X662_GPU);
}

/* the charger: X662's RT9470D, or the first known supply that has an online state */
static inline const char *hw_charger(void)
{
	static char path[192];
	static bool asked;
	if (!asked) {
		asked = true;
		snprintf(path, sizeof(path), "%s", HW_X662_CHARGER);
		FILE *f = fopen(HW_X662_CHARGER "/online", "r");
		if (f) {
			fclose(f);
		} else {
			for (int i = 0; i < 6; i++) {
				const char *names[] = { "rt9471-5-0053", "usb-charger-0", "ac", "usb", "AC", "USB" };
				char probe[160];
				snprintf(probe, sizeof(probe), "/sys/class/power_supply/%s/online", names[i]);
				if ((f = fopen(probe, "r"))) {
					fclose(f);
					snprintf(path, sizeof(path), "/sys/class/power_supply/%s", names[i]);
					break;
				}
			}
		}
	}
	return path;
}

/* "<node>/<leaf>" in one of four rotating buffers */
static inline const char *hw_file(const char *node, const char *leaf)
{
	static char buf[4][256];
	static int next;
	char *out = buf[next++ % 4];
	snprintf(out, sizeof(buf[0]), "%s/%s", node, leaf);
	return out;
}

/* the phone has this (Device1.Capabilities: "modem", "haptics", "sensors"...);
 * -1 when ztOSIAL cannot say, so the caller looks for itself */
static inline int hw_has(const char *capability)
{
#ifdef HAVE_ZTOS_IAL
	if (ztos_ial_has(NULL, "Device1"))
		return ztos_ial_has_capability(NULL, capability);
#else
	(void)capability;
#endif
	return -1;
}

#endif
