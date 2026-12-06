/* pdispd: the refresh rates learned per device and transport, kept in the learned_rates file (docs/lifecycle.md, Stable
 * rate). */
#include "pdispd.h"

/* ================= the control socket (docs/control.md) =================
 * The state a GUI shows, kept up to date by the streaming loop; control.c copies it into its own thread. */

/* ---- the rates learned per device and transport: "<first 16 bytes of its key in hex><u or n> <rate Hz> <the cap in Hz
 * when it was learned>" per line. The device decides what its decoder can do and the transport what the link can: a
 * rate that works over USB says nothing about Wi-Fi. ---- */
#define RATES_KEY_LEN 33
static void rates_key(const uint8_t pub[PC_DH_LEN], bool usb, char out[RATES_KEY_LEN + 1])
{
	for (int i = 0; i < 16; i++)
		snprintf(out + 2 * i, 3, "%02x", pub[i]);
	out[32] = usb ? 'u' : 'n';
	out[33] = 0;
}

/* The rate known to be sustainable for this device, if it was learned under a cap at least as high as today's (a higher
 * cap is a new question; a cap of 0 is auto, higher than any number). */
unsigned rates_load(struct pdispd *x, const uint8_t pub[PC_DH_LEN], bool usb)
{
	if (!x->rates_path[0])
		return 0;
	FILE *f = fopen(x->rates_path, "r");
	if (!f)
		return 0;
	char key[RATES_KEY_LEN + 1], line[200];
	unsigned hz = 0, cap, found = 0;
	rates_key(pub, usb, key);
	while (fgets(line, sizeof line, f)) {
		char k[40];
		if (sscanf(line, "%39s %u %u", k, &hz, &cap) == 3 && !strcmp(k, key)) {
			found = (ratestep_cap_covers(cap, x->C.max_hz_mhz / 1000) && hz >= 24) ? hz : 0;
			break;
		}
	}
	fclose(f);
	return found;
}

void rates_save(struct pdispd *x, const uint8_t pub[PC_DH_LEN], bool usb, unsigned hz, unsigned cap)
{
	if (!x->rates_path[0])
		return;
	char key[RATES_KEY_LEN + 1], tmp[1120], line[200];
	rates_key(pub, usb, key);
	snprintf(tmp, sizeof tmp, "%s.tmp", x->rates_path);
	FILE *o = fopen(tmp, "w");
	if (!o)
		return;
	FILE *f = fopen(x->rates_path, "r");
	while (f && fgets(line, sizeof line, f))
		if (strncmp(line, key, RATES_KEY_LEN))
			fputs(line, o);
	fprintf(o, "%s %u %u\n", key, hz, cap);
	if (f)
		fclose(f);
	fclose(o);
	if (rename(tmp, x->rates_path))
		unlink(tmp);
}

void rates_clear(struct pdispd *x)
{
	if (x->rates_path[0])
		unlink(x->rates_path);
}
