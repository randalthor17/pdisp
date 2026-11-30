/* pdispd: pairing. Asks the user, through the -A command, whether a new device may connect (docs/security.md). */
#include "pdispd.h"

/* Waits for one line on stdin (the pairing prompt's answer). Returns its first character lowercased, 0 on end of input
 * or error, or -1 on timeout. */
static int read_answer(int timeout_ms)
{
	struct pollfd p = {.fd = 0, .events = POLLIN};
	int c = 0, first = 1;
	for (;;) {
		int r = poll(&p, 1, timeout_ms);
		if (r == 0)
			return -1;
		if (r < 0) {
			if (errno == EINTR && !pdispd_stop)
				continue;
			return 0;
		}
		char ch;
		ssize_t n = read(0, &ch, 1);
		if (n <= 0)
			return first ? 0 : c;
		if (ch == '\n')
			return c ? c : 'n';
		if (first && ch != ' ') {
			c = (ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch;
			first = 0;
		}
	}
}

/* Runs the pairing prompt command (-A) through sh with PDISP_PEER_NAME, PDISP_PEER_KEY and PDISP_PAIR_CODE set, and
 * waits for it: exit status 0 allows the device for good, 2 allows it this time only, anything else denies. Returns the
 * same letters as read_answer: y, o, n, or -1 on timeout. */
static int ask_command(const char *cmd, const char *name, const char *fp, unsigned code, int timeout_ms)
{
	pid_t pid = fork();
	if (pid < 0)
		return 'n';
	if (pid == 0) {
		char codebuf[16];
		snprintf(codebuf, sizeof codebuf, "%06u", code);
		setenv("PDISP_PEER_NAME", name, 1);
		setenv("PDISP_PEER_KEY", fp, 1);
		setenv("PDISP_PAIR_CODE", codebuf, 1);
		int dn = open("/dev/null", O_RDONLY);
		if (dn >= 0) {
			dup2(dn, 0);
			close(dn);
		}
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	uint64_t deadline = net_now_us() + (uint64_t)timeout_ms * 1000;
	int st = 0;
	for (;;) {
		pid_t w = waitpid(pid, &st, WNOHANG);
		if (w == pid)
			break;
		if (w < 0 && errno != EINTR)
			return 'n';
		if (pdispd_stop || net_now_us() >= deadline) {
			kill(pid, SIGTERM);
			waitpid(pid, &st, 0);
			return pdispd_stop ? 'n' : -1;
		}
		struct timespec ts = {0, 50 * 1000 * 1000};
		nanosleep(&ts, NULL);
	}
	if (!WIFEXITED(st))
		return 'n';
	return WEXITSTATUS(st) == 0 ? 'y' : WEXITSTATUS(st) == 2 ? 'o' : 'n';
}

/* Decides whether a device whose key the handshake proved may use this PC. Returns 1 to continue; otherwise the device
 * has been told why and the caller ends the session. */
int authorize(struct pdispd *x, struct net_ctl *ctl, const struct hs_peer *peer, const char *ks_path)
{
	char fp[IDENTITY_FINGERPRINT_LEN], known[64];
	identity_fingerprint(peer->pub, fp);
	int k = keystore_find(ks_path, peer->pub, known, sizeof known);
	if (k > 0) {
		LOG("authorised device '%s' (key %s)", known, fp);
		return 1;
	}
	if (k < 0) {
		LOG("cannot read %s: %s", ks_path, strerror(-k));
		reject(ctl, 2, "this PC cannot read its list of authorised devices");
		return 0;
	}
	LOG("unknown device '%s' (key %s), pairing code %06u", peer->name, fp, peer->sas);
	if (x->C.pair_mode == PAIR_DENY) {
		reject(ctl, 2, "this device is not authorised");
		return 0;
	}
	if (x->C.pair_mode == PAIR_ACCEPT) {
		LOG("WARNING: -P accept: authorising '%s' without asking", peer->name);
		int e = keystore_add(ks_path, peer->pub, peer->name);
		if (e)
			LOG("could not save the key: %s", strerror(-e));
		return 1;
	}
	net_ctl_send(ctl, PROTO_CTL_PAIRING_REQUIRED, NULL, 0); /* the device shows its own copy of the code */
	int a = control_pair_ask(peer->name, fp, peer->sas, 90000,
				 &pdispd_stop); /* a GUI that listens for pairing requests asks the user */
	if (a != -2) {
		/* answered (or timed out) there */
	} else if (x->C.pair_cmd) {
		a = ask_command(x->C.pair_cmd, peer->name, fp, peer->sas, 90000);
	} else {
		fprintf(stderr,
			"\nA device wants to use this PC as a second monitor.\n   name: %s\n   key:  %s\n   code: %06u "
			"  (it must be the same on the device's screen)\n"
			"Allow it?  [y] always  [o] this time only  [N] no: ",
			peer->name, fp, peer->sas);
		fflush(stderr);
		a = read_answer(90000);
	}
	if (a == 'y' || a == 'o') {
		fprintf(stderr, "\n");
		if (a == 'y') {
			int e = keystore_add(ks_path, peer->pub, peer->name);
			if (e)
				LOG("could not save the key: %s", strerror(-e));
			else
				LOG("authorised '%s' (key %s) for good", peer->name, fp);
		} else {
			LOG("authorised '%s' (key %s) for this session only", peer->name, fp);
		}
		return 1;
	}
	fprintf(stderr, "\n");
	if (a == -1) {
		LOG("no answer: pairing with '%s' timed out", peer->name);
		reject(ctl, 6, "pairing timed out on the PC");
	} else {
		LOG("pairing with '%s' was denied", peer->name);
		reject(ctl, 5, "pairing was denied on the PC");
	}
	return 0;
}
