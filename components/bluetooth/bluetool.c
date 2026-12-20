/*
 * bluetool: in place of Apple's /usr/sbin/BlueTool (job com.apple.BlueTool), and what starts bluetoothd once the kernel has the
 * controller up (job com.ioshyper.btkick: "bluetool kick"). 2026-11-24, for iOS 27 (24A437); 16.5's was dada's src/bluetool.c.
 *
 * For a controller on a UART (transport-encoding 1 to 5) bluetoothd asks BlueTool over XPC to run a script of its own before it
 * uses the controller: a message { kMsgId: "RunBuiltinScript", kMsgArgs: { script: "boot" | "init" | "deepsleep", btaddress } }
 * (24A437's bluetoothd: 0x1004d2444, from 0x1004d32a4, 0x1004d4150 and 0x1004d4218). Apple's knows the scripts of Apple's and
 * Broadcom's chips only. Here the kernel has done all of it (drivers/board/bt_uart.c, boot-arg bt=2), so each is answered done.
 * The answer as bluetoothd reads it (0x1004d2914): result (int64, 0 = done; 10 and 13 are failures it tells apart), firmware
 * (string), manufacturer (int64; the two go into a line for its statistics).
 *
 * kick: bluetoothd looks for the controller once, when it starts, and ends with status 0 when there is none ("No bluetooth on this
 * device.") -- and the firmware's download takes the line about half a minute, so it has looked before. Once the service
 * "bluetooth" is there (board_bt_publish), one of bluetoothd's own Mach services is sent a message, which has launchd start it.
 * Nothing is done in a boot without bt=2.
 *
 * (miatoll/Pixel 4a, ours) BlueTool's boot contract answered for a controller the kernel has started already (board/bt_uart.c,
 * bt=2). bluetoothd powers its controller by asking com.apple.BlueTool to run the "boot" script (then "init"): Apple's
 * BlueTool drives Apple's and Broadcom's chips, finds none here and never answers -- "BlueTool timed out running boot
 * script!" every 30 s and the stack never starts: Settings shows Bluetooth on and finds nothing (Pixel 4a, iOS 27.2,
 * 2026-11-25). The kernel has given the controller its firmware before Darwin sees it, so "boot" and "init" are answered
 * with success once the kernel's side is there -- the service "bluetooth" and the kernel control
 * com.apple.uart.sk.bluetooth -- waiting for them (the controller comes a minute or so after boot: bt_delay); no answer
 * at all while it is not there (bluetoothd asks again). Other scripts are answered done at once; any request other than
 * RunBuiltinScript is refused (ENOTSUP). No script of Apple's is run. After the 16.5 port's umi_bluetool (the Mi 10S port's).
 * Only root and mobile (bluetoothd) are answered.
 *
 * Ways in (root26-darwin.sh): /hakios/bin/bluetool or /hakios/bin/hakios-bluetool as com.apple.BlueTool's job (both this
 * file); "bluetool kick" as com.ioshyper.btkick; on a system image built before, Apple's BlueTool is started and
 * libhakios-bluetool.dylib (this file with -DHAKIOS_BLUETOOL_LIBRARY, etc/inject.conf) takes its place from a
 * constructor: BlueTool's own main never runs.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* (theos' SDK has no <xpc/xpc.h>: the few functions used here, as libxpc in libSystem exports them) */
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
typedef void (^xpc_handler_t)(xpc_object_t object);
extern const struct _xpc_type_s _xpc_type_dictionary, _xpc_type_connection;
#define XPC_TYPE_DICTIONARY     (&_xpc_type_dictionary)
#define XPC_TYPE_CONNECTION     (&_xpc_type_connection)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern const char *xpc_dictionary_get_string(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_create(const char *const *keys, const xpc_object_t *values, size_t count);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern void xpc_dictionary_set_int64(xpc_object_t dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_string(xpc_object_t dictionary, const char *key, const char *string);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_connection_cancel(xpc_connection_t connection);
extern uid_t xpc_connection_get_euid(xpc_connection_t connection);
extern void xpc_release(xpc_object_t object);
/* (in libxpc on iOS too, marked unavailable in its SDK header) */
extern xpc_connection_t mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
    __asm__("_xpc_connection_create_mach_service");

/* (the kernel control ABI, also left out: struct ctl_info, CTLIOCGINFO) */
struct control_info {
	uint32_t id;
	char name[96];
};
#define CONTROL_GET_INFO 0xc0644e03UL
#define SYSPROTO_CONTROL 2

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "bluetool[%d]: ", getpid()), fd;
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	(void)write(2, line, (size_t)n);         /* (stderr: the job's log, where hakios-bluetool said it) */
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

/* 0 once the kernel's side is there; ENODEV without the service, ENOENT without the kernel control */
static int
controller_ready(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("bluetooth"));
	struct control_info info = { 0 };
	int fd, result;

	if (!service) {
		return ENODEV;
	}
	IOObjectRelease(service);
	fd = socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);
	if (fd < 0) {
		return errno;
	}
	strlcpy(info.name, "com.apple.uart.sk.bluetooth", sizeof(info.name));
	result = ioctl(fd, CONTROL_GET_INFO, &info) < 0 ? ENOENT : 0;
	close(fd);
	return result;
}

static void
answer(xpc_connection_t peer, xpc_object_t message)
{
	const char *id = xpc_dictionary_get_string(message, "kMsgId");
	xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs"), reply;
	const char *script = args != NULL && xpc_get_type(args) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_string(args, "script") : NULL;
	int result = ENOTSUP;

	if (peer == NULL || (reply = xpc_dictionary_create_reply(message)) == NULL) {
		return;
	}
	if (id != NULL && strcmp(id, "RunBuiltinScript") == 0) {
		result = 0;
		if (script != NULL && (strcmp(script, "boot") == 0 || strcmp(script, "init") == 0)) {
			/* up to 25 s (bluetoothd gives BlueTool 30 and asks again): "not ready" makes it give up, so no answer at all
			 * then -- the service "bluetooth" is there from boot (board/bt_uart.c) and the controller a minute later */
			for (int tries = 0; tries < 100 && (result = controller_ready()) != 0; tries++) {
				usleep(250000);
			}
			if (result != 0) {
				say("%.48s: the controller is not there yet (%s): bluetoothd asks again", script, strerror(result));
				xpc_release(reply);
				return;
			}
		}
	}
	say("%.48s, script %.48s: %s", id ? id : "(no id)", script ? script : "(none)",
	    result == 0 ? "done (the kernel brought the controller up)" : strerror(result));
	xpc_dictionary_set_int64(reply, "result", result);
	if (result == 0) {
		xpc_dictionary_set_int64(reply, "manufacturer", 15);
		xpc_dictionary_set_string(reply, "firmware", "Qualcomm, brought up by the kernel");
		xpc_dictionary_set_string(reply, "output", "");
	}
	xpc_connection_send_message(peer, reply);
	xpc_release(reply);
}

static int
serve(void)
{
	xpc_connection_t listener = mach_service("com.apple.BlueTool", dispatch_get_main_queue(), XPC_CONNECTION_MACH_SERVICE_LISTENER);

	setbuf(stderr, NULL);
	if (listener == NULL) {
		say("no Mach service com.apple.BlueTool");
		return 1;
	}
	xpc_connection_set_event_handler(listener, ^(xpc_object_t object) {
		xpc_connection_t peer = (xpc_connection_t)object;
		uid_t uid;

		if (xpc_get_type(object) != XPC_TYPE_CONNECTION) {
			return;
		}
		uid = xpc_connection_get_euid(peer);
		if (uid != 0 && uid != 501) {
			return;         /* (bluetoothd runs as mobile; nobody else asks this) */
		}
		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			if (xpc_get_type(message) == XPC_TYPE_DICTIONARY) {
				answer(peer, message);
			}
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
	say("serving com.apple.BlueTool (boot and init answered for the kernel's controller)");
	dispatch_main();
}

static bool
controller_there(void)
{
	io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceNameMatching("bluetooth"));

	if (service == IO_OBJECT_NULL) {
		return false;
	}
	IOObjectRelease(service);
	return true;
}

static int
kick(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments);
	unsigned waited = 0;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || strstr(arguments, "bt=2") == NULL) {
		return 0;                               /* (no controller in this boot) */
	}
	while (!controller_there()) {
		if (waited >= 300) {
			say("kick: no service \"bluetooth\" within 300 s: bluetoothd is left alone");
			return 0;
		}
		sleep(1);
		waited++;
	}
	say("kick: the controller is there (after %u s): bluetoothd started", waited);
	for (unsigned i = 0; i < 3; i++) {
		/* (it may be on its way out, having looked a moment too early: again) */
		xpc_connection_t c = mach_service("com.apple.server.bluetooth.general.xpc", NULL, 0);
		xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);

		xpc_connection_set_event_handler(c, ^(xpc_object_t event) { (void)event; });
		xpc_connection_resume(c);
		xpc_connection_send_message(c, message);
		xpc_release(message);
		sleep(15);
		xpc_connection_cancel(c);
		xpc_release(c);
	}
	return 0;
}

#ifdef HAKIOS_BLUETOOL_LIBRARY
__attribute__((constructor))
static void
take_over(void)
{
	exit(serve());
}
#else
int
main(int argc, char **argv)
{
	return argc > 1 && strcmp(argv[1], "kick") == 0 ? kick() : serve();
}
#endif
