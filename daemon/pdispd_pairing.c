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

/* Runs the prompt command (-A) through sh with PDISP_ASK_KIND (pair or connect), PDISP_PEER_NAME, PDISP_PEER_KEY and
 * PDISP_PAIR_CODE set, and waits for it: exit status 0 allows the device for good, 2 allows it this time only, anything
 * else denies. Returns the same letters as read_answer: y, o, n, or -1 on timeout. */
static int ask_command(const char *cmd, const char *kind, const char *name, const char *fp, unsigned code,
		       int timeout_ms)
{
	pid_t pid = fork();
	if (pid < 0)
		return 'n';
	if (pid == 0) {
		char codebuf[16];
		snprintf(codebuf, sizeof codebuf, "%06u", code);
		setenv("PDISP_ASK_KIND", kind, 1); /* pair or connect */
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

/* Asks the PC's user, through the first way that exists: a GUI that listens for requests, the -A command, or the
 * terminal. `kind` is "pair" or "connect". Returns 'y' (allow for good: only meaningful for pairing), 'o' (this time
 * only), 'n', or -1 when nobody answered in time. */
int ask_pc_user(struct pdispd *x, const char *kind, const char *name, const char *fp, unsigned code, int timeout_ms)
{
	int a = control_pair_ask(kind, name, fp, code, timeout_ms, &pdispd_stop);
	if (a != -2)
		return a; /* answered, or timed out, there */
	if (x->C.pair_cmd)
		return ask_command(x->C.pair_cmd, kind, name, fp, code, timeout_ms);
	if (!strcmp(kind, "pair"))
		fprintf(stderr,
			"\nA device wants to pair with this PC.\n   name: %s\n   key:  %s\n   code: %06u   (it must be "
			"the same on the device's screen)\n"
			"Pair it?  [y] yes  [N] no: ",
			name, fp, code);
	else
		fprintf(stderr,
			"\nA paired device wants to start a session on this PC.\n   name: %s\n   key:  %s\nAllow it?  "
			"[y] yes  [N] no: ",
			name, fp);
	fflush(stderr);
	int r = read_answer(timeout_ms);
	fprintf(stderr, "\n");
	return r;
}

/* HELLO with purpose PAIR: the one-time step that makes a device trusted. Sends PAIRED when the key is (now) stored, or
 * REJECT. The connection ends either way: no session and no monitor. Returns 1 when the device is paired. */
int pair_device(struct pdispd *x, struct net_ctl *ctl, const struct hs_peer *peer, const char *ks_path)
{
	char fp[IDENTITY_FINGERPRINT_LEN], known[64];
	identity_fingerprint(peer->pub, fp);
	int k = keystore_find(ks_path, peer->pub, known, sizeof known);
	if (k < 0) {
		LOG("cannot read %s: %s", ks_path, strerror(-k));
		reject(ctl, 2, "this PC cannot read its list of paired devices");
		return 0;
	}
	if (k > 0) {
		LOG("'%s' (key %s) is already paired", known, fp);
		net_ctl_send(ctl, PROTO_CTL_PAIRED, NULL, 0);
		return 1;
	}
	LOG("unknown device '%s' (key %s), pairing code %06u", peer->name, fp, peer->sas);
	if (x->C.pair_mode == PAIR_DENY) {
		reject(ctl, 2, "this PC does not pair new devices");
		return 0;
	}
	int a = 'y';
	if (x->C.pair_mode == PAIR_ACCEPT) {
		LOG("WARNING: -P accept: pairing '%s' without asking", peer->name);
	} else {
		net_ctl_send(ctl, PROTO_CTL_PAIRING_REQUIRED, NULL, 0); /* the device shows its own copy of the code */
		a = ask_pc_user(x, "pair", peer->name, fp, peer->sas, 90000);
	}
	if (a == 'y') { /* pairing is for good: "this time only" is not an answer to it, so it does not pair */
		int e = keystore_add(ks_path, peer->pub, peer->name);
		if (e) {
			LOG("could not save the key: %s", strerror(-e));
			reject(ctl, 2, "this PC could not save the pairing");
			return 0;
		}
		LOG("paired '%s' (key %s)", peer->name, fp);
		net_ctl_send(ctl, PROTO_CTL_PAIRED, NULL, 0);
		return 1;
	}
	if (a == -1) {
		LOG("no answer: pairing with '%s' timed out", peer->name);
		reject(ctl, 6, "pairing timed out on the PC");
	} else {
		LOG("pairing with '%s' was denied", peer->name);
		reject(ctl, 5, "pairing was denied on the PC");
	}
	return 0;
}

/* HELLO with purpose CONNECT: the device must already be paired, and the PC's user accepts each connection. Returns 1
 * to go on; otherwise the device has been told why (REJECT 7 not paired, 8 refused, 9 no answer) and the caller ends
 * the session. */
int authorize_connect(struct pdispd *x, struct net_ctl *ctl, const struct hs_peer *peer, const char *ks_path)
{
	char fp[IDENTITY_FINGERPRINT_LEN], known[64];
	identity_fingerprint(peer->pub, fp);
	int k = keystore_find(ks_path, peer->pub, known, sizeof known);
	if (k < 0) {
		LOG("cannot read %s: %s", ks_path, strerror(-k));
		reject(ctl, 2, "this PC cannot read its list of paired devices");
		return 0;
	}
	if (k == 0) {
		if (x->C.pair_mode == PAIR_ACCEPT) { /* development: no separate pairing step */
			LOG("unknown device '%s' (key %s), pairing code %06u", peer->name, fp, peer->sas);
			LOG("WARNING: -P accept: pairing '%s' without asking", peer->name);
			int e = keystore_add(ks_path, peer->pub, peer->name);
			if (e)
				LOG("could not save the key: %s", strerror(-e));
			return 1;
		}
		LOG("'%s' (key %s) is not paired: it must pair first", peer->name, fp);
		reject(ctl, 7, "this device is not paired with this PC: pair it first");
		return 0;
	}
	if (x->C.connect_mode == PAIR_ACCEPT) {
		LOG("WARNING: accepting the connection of '%s' without asking (-Q accept)", known);
		return 1;
	}
	if (x->C.connect_mode == PAIR_DENY) {
		LOG("the connection of '%s' was refused (-Q deny)", known);
		reject(ctl, 8, "this PC does not accept connections");
		return 0;
	}
	net_ctl_send(ctl, PROTO_CTL_CONNECT_PENDING, NULL, 0); /* so the device can say it is waiting for the PC */
	LOG("'%s' (key %s) asks to connect: asking the user", known, fp);
	int a = ask_pc_user(x, "connect", known, fp, 0, 30000);
	if (a == 'y' || a == 'o') {
		LOG("connection of '%s' accepted", known);
		return 1;
	}
	if (a == -1) {
		LOG("no answer: the connection of '%s' timed out", known);
		reject(ctl, 9, "the PC's user did not answer in time");
	} else {
		LOG("the connection of '%s' was refused", known);
		reject(ctl, 8, "the connection was refused on the PC");
	}
	return 0;
}
