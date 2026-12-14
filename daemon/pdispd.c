/* pdispd: the pdisp daemon. Accepts one phone on TCP, creates a virtual monitor sized for it, then captures the
 * monitor, encodes it and streams it over UDP with loss repair (docs/protocol.md). When the phone reports a new display
 * size (rotation) the output, encoder and sender are rebuilt in a new epoch and the phone is told with RECONFIGURE.
 *
 *   pdispd [-p PORT] [-n NAME] [-t SERIAL] [-m WxH@HZ] [-R MAXHZ] [-b KBPS] [-B MAXKBPS] [-F REFINE_FRAMES] [-r NODE]
 * [-d CARD] [-S SECS]
 *
 * Exit: 0 after the phone left or -S elapsed, 1 on error, 3 if there is no free evdi device.
 */
#include "pdispd.h"

#include <stdarg.h>

volatile sig_atomic_t pdispd_stop;
static void on_signal(int sig)
{
	pdispd_stop = sig; /* which signal: Ctrl-C ends the session for good, SIGTERM (a service stop or restart) may be
			      followed by a start */
}

uint64_t pdispd_t_start;

__thread char pdispd_log_tag[48];

void pdispd_log(const char *fmt, ...)
{
	char line[1024];
	int n = snprintf(line, sizeof line, "[%8.3f] ", (net_now_us() - pdispd_t_start) / 1e6);
	if (pdispd_log_tag[0] && n > 0 && (size_t)n < sizeof line)
		n += snprintf(line + n, sizeof line - (size_t)n, "%s: ", pdispd_log_tag);
	va_list ap;
	va_start(ap, fmt);
	if (n > 0 && (size_t)n < sizeof line)
		n += vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n > sizeof line - 2)
		n = (int)sizeof line - 2;
	line[n++] = '\n';
	(void)!write(2, line, (size_t)n);
}

static void pdispd_init(struct pdispd *x)
{
	memset(x, 0, sizeof *x);
	x->root = x;
	pthread_mutex_init(&x->cs_mu, NULL);
	x->C = (struct config){.connect_mode = PAIR_ASK,
			       .port = 47110,
			       .max_hz_mhz = 0, /* 0: auto, no cap: the best rate the device offers */
			       .bitrate = 12000,
			       .max_bitrate = 40000,
			       .name = "pdisp",
			       .serial_text = "PDISP0001",
			       .serial = 1,
			       .card = -1,
			       .grace_secs = 30,
			       .codecs = CODEC_SET_ALL,
			       .coded_percent = 100,
			       .max_devices = 2};
	pthread_mutex_init(&x->root->initiate_mu, NULL);
	pthread_mutex_init(&x->root->reg_mu, NULL);
	atomic_store(&x->root->discovery_on, 1);
	atomic_store(&x->root->usb_on, 1);
	x->brightness = -1;
	x->brightness_sent = -1;
	x->lfd = -1;
	x->shared_ufd = x->route_fd = x->sess_fd = -1;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [options]\n"
		"  -p PORT     TCP and UDP port (default 47110)\n"
		"  -D N        serve up to N devices at once, each in a thread of its own (default 2; 0 is the old "
		"loop, one at a time)\n"
		"  -n NAME     monitor name, up to 13 characters (default pdisp)\n"
		"  -t TEXT     serial text, up to 13 characters (default PDISP0001)\n"
		"  -N SERIAL   binary EDID serial (default 1)\n"
		"  -m WxH@HZ   use this mode instead of the phone's native size\n"
		"  -R MAXHZ    highest refresh rate to pick from the phone's list; 0 or auto (the default): no cap, "
		"the best rate the device offers, stepping\n"
		"              down by itself if it cannot keep up and probing upwards again after a long stable "
		"stretch\n"
		"  -b KBPS     initial bitrate (default 12000; the controller raises it while the link allows)\n"
		"  -B KBPS     highest bitrate (default 40000)\n"
		"  -r NODE     VAAPI render node (default: first that can encode the codec)\n"
		"  -c CODECS   video codecs to allow: hevc, h264 or hevc,h264 (default both; HEVC is used when the "
		"phone has it too, else H.264)\n"
		"  -d CARD     evdi card (default: first free)\n"
		"  -S SECS     stop streaming after this long (default: until the phone leaves)\n"
		"  -W          with -u: also listen on the network (a cable and Wi-Fi at the same time)\n"
		"  -u          serve a tablet over USB (AOA accessory mode) instead of the network; keeps waiting for "
		"the next\n"
		"              plug-in after each session unless -S is given\n"
		"  -V VID      with -u, only consider this USB vendor id in hex (e.g. 04e8)\n"
		"  -K DIR      identity and authorized_keys directory (default ~/.config/pdisp)\n"
		"  -P MODE     a device that is not authorised yet: ask (prompt on stdin, the default), accept (add "
		"it: development)\n"
		"  -Q MODE     what to do when a paired device asks to start a session: ask (the default: the user is "
		"asked every time),\n"
		"              accept (development, or a PC nobody sits at), deny. -P accept implies -Q accept unless "
		"-Q is given\n"
		"  -A COMMAND  with -P ask: run COMMAND (through sh) to ask the user instead of reading stdin; "
		"PDISP_PEER_NAME, PDISP_PEER_KEY and PDISP_PAIR_CODE are set;\n"
		"              exit status 0 allows the device for good, 2 this time only, anything else denies "
		"(contrib/pdisp-pair-prompt)\n"
		"              or deny\n"
		"  -T          do not create a touchscreen for the phone's touches\n"
		"  -M          do not announce this PC on the local network (mDNS, so the app can list it)\n"
		"  -H CMD      run this shell command once the touchscreen exists, with PDISP_OUTPUT (connector, if "
		"known), PDISP_OUTPUT_ID\n"
		"              (\"make model serial\" as the compositor names it), PDISP_TOUCH_DEVICE, PDISP_WIDTH, "
		"PDISP_HEIGHT set: use it\n"
		"              to bind the touchscreen to the virtual output (see docs/touch.md)\n"
		"  -I          INSECURE: no handshake and no encryption; for development only\n"
		"  -s PERCENT  encode the picture at this percentage of the virtual output, each way (25 to 100, "
		"default 100): the encoder scales it\n"
		"              down and the phone stretches it back, which saves encode time and bitrate\n"
		"  -g SECS     when the link to the phone is lost (cable pulled, Wi-Fi gone, phone asleep), keep the "
		"virtual monitor this long for\n"
		"              it to come back, so windows stay where they are; then remove it (default 30, 0 = remove "
		"it at once). A phone that\n"
		"              disconnects on purpose or locks its screen is removed at once.\n"
		"  -o          serve one session and exit (default: keep waiting for the next device)\n",
		argv0);
}

int main(int argc, char **argv)
{
	struct pdispd ctx;
	struct pdispd *x = &ctx;
	pdispd_init(x);
	int opt;
	double run_secs = 0;
	{ /* static refinement settings; environment variables while the defaults are being worked out */
		const char *e;
		/* Static refinement (docs/quality.md): 40 pictures of the same screen, each a little better, once it
		 * has not changed for 150 ms. */
		x->C.refine_frames = (e = getenv("PDISP_REFINE_FRAMES")) ? (unsigned)atoi(e) : 40;
		x->C.refine_min_qp = (e = getenv("PDISP_REFINE_MINQP")) ? (unsigned)atoi(e) : 4;
		x->C.refine_gap_ms = (e = getenv("PDISP_REFINE_GAP_MS")) ? (unsigned)atoi(e) : 50;
		x->C.refine_settle_ms = (e = getenv("PDISP_REFINE_SETTLE_MS")) ? (unsigned)atoi(e) : 150;
		x->C.refine_start_qp = (e = getenv("PDISP_REFINE_QP0")) ? (unsigned)atoi(e) : 22;
		x->C.refine_rate_percent = (e = getenv("PDISP_REFINE_RATE_PCT")) ? (unsigned)atoi(e) : 50;
	}
	while ((opt = getopt(argc, argv, "p:n:t:N:m:R:b:B:r:c:s:d:S:g:uWV:K:P:Q:A:H:F:C:D:TMIho")) != -1) {
		switch (opt) {
		case 'p':
			x->C.port = (unsigned)atoi(optarg);
			break;
		case 's':
			x->C.coded_percent = (unsigned)atoi(optarg);
			if (x->C.coded_percent < CODED_PERCENT_MIN || x->C.coded_percent > CODED_PERCENT_MAX) {
				fprintf(stderr, "-s: %u is not between %d and %d\n", x->C.coded_percent,
					CODED_PERCENT_MIN, CODED_PERCENT_MAX);
				return 2;
			}
			x->cli_set |= CONF_SCALE;
			break;
		case 'F':
			x->C.refine_frames = (unsigned)atoi(optarg);
			x->cli_set |= CONF_F;
			break; /* static refinement pictures; 0 = off */
		case 'n':
			x->C.name = optarg;
			break;
		case 't':
			x->C.serial_text = optarg;
			break;
		case 'N':
			x->C.serial = (uint32_t)strtoul(optarg, NULL, 0);
			break;
		case 'm': {
			double hz;
			if (sscanf(optarg, "%ux%u@%lf", &x->C.force_w, &x->C.force_h, &hz) != 3) {
				usage(argv[0]);
				return 2;
			}
			x->C.force_mhz = (unsigned)(hz * 1000 + 0.5);
			break;
		}
		case 'R':
			x->C.max_hz_mhz = (unsigned)(atof(optarg) * 1000);
			x->cli_set |= CONF_R;
			break;
		case 'b':
			x->C.bitrate = (unsigned)atoi(optarg);
			x->cli_set |= CONF_B;
			break;
		case 'B':
			x->C.max_bitrate = (unsigned)atoi(optarg);
			x->cli_set |= CONF_BMAX;
			break;
		case 'r':
			x->C.render_node = optarg;
			break;
		case 'c':
			x->C.codecs = codec_set_parse(optarg);
			if (!x->C.codecs) {
				fprintf(stderr, "-c: hevc, h264 or hevc,h264\n");
				return 2;
			}
			x->cli_set |= CONF_CODECS;
			break;
		case 'd':
			x->C.card = atoi(optarg);
			break;
		case 'S':
			run_secs = atof(optarg);
			break;
		case 'u':
			x->C.usb = true;
			break;
		case 'W':
			x->C.also_net = true;
			break;
		case 'K':
			x->C.config_dir = optarg;
			break;
		case 'A':
			x->C.pair_cmd = optarg;
			break;
		case 'C':
			x->C.control_path = optarg;
			break;
		case 'P':
			if (!strcmp(optarg, "ask"))
				x->C.pair_mode = PAIR_ASK;
			else if (!strcmp(optarg, "accept"))
				x->C.pair_mode = PAIR_ACCEPT;
			else if (!strcmp(optarg, "deny"))
				x->C.pair_mode = PAIR_DENY;
			else {
				usage(argv[0]);
				return 2;
			}
			break;
		case 'Q':
			if (!strcmp(optarg, "ask"))
				x->C.connect_mode = PAIR_ASK;
			else if (!strcmp(optarg, "accept"))
				x->C.connect_mode = PAIR_ACCEPT;
			else if (!strcmp(optarg, "deny"))
				x->C.connect_mode = PAIR_DENY;
			else {
				usage(argv[0]);
				return 2;
			}
			x->cli_set |= CONF_Q;
			break;
		case 'I':
			x->C.insecure = true;
			break;
		case 'T':
			x->C.no_touch = true;
			break;
		case 'M':
			x->C.no_mdns = true;
			break;
		case 'H':
			x->C.touch_hook = optarg;
			break;
		case 'o':
			x->C.once = true;
			break;
		case 'D':
			x->C.max_devices = (unsigned)atoi(optarg);
			x->cli_set |= CONF_D;
			if (x->C.max_devices > CTL_MAX_SESSIONS) {
				fprintf(stderr, "-D takes 0 to %d\n", CTL_MAX_SESSIONS);
				return 2;
			}
			break;
		case 'g':
			x->C.grace_secs = (unsigned)atoi(optarg);
			x->cli_set |= CONF_G;
			break;
		case 'V':
			x->C.usb_vid = (unsigned)strtoul(optarg, NULL, 16);
			break;
		default:
			usage(argv[0]);
			return 2;
		}
	}
	if (x->C.pair_mode == PAIR_ACCEPT && !(x->cli_set & CONF_Q))
		x->C.connect_mode = PAIR_ACCEPT; /* -P accept is the development switch: it accepts everything, unless
						    -Q says otherwise */
	struct sigaction sa = {.sa_handler = on_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	pdispd_t_start = net_now_us();

	if ((x->C.usb || !x->C.once) && run_secs <= 0) {
		/* one child per plug-in: a session leaves the evdi device, encoder and sockets in a state that is
		 * simplest to throw away */
		while (!pdispd_stop) {
			pid_t pid = fork();
			if (pid < 0) {
				perror("fork");
				return 1;
			}
			if (pid == 0)
				return run_session(x, 0);
			int status = 0;
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR && !pdispd_stop) {
			}
			if (pdispd_stop) {
				kill(pid, pdispd_stop == SIGINT
						  ? SIGINT
						  : SIGTERM); /* the same signal: Ctrl-C ends the session for good, a
								 stop may be followed by a start */
				waitpid(pid, &status, 0);
				break;
			}
			if (WIFEXITED(status) && WEXITSTATUS(status) == 3)
				return 3; /* no evdi device: waiting will not help */
			struct timespec nap = {1, 0};
			nanosleep(&nap, NULL);
		}
		return 0;
	}
	return run_session(x, run_secs);
}
