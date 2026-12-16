/*
 * CoreBluetooth's synchronous requests answered "nothing" at once, while this phone has no Bluetooth (etc/inject.conf
 * names the programs: chronod).
 *
 * bluetoothd finds no Bluetooth here and leaves the moment it starts ("No bluetooth on this device"); launchd starts
 * it again when it is asked for, and it leaves again. A synchronous request to it (-[CBXpcConnection sendSyncMsg:
 * args:]) is never answered. chronod, the widgets' daemon, asks one while it reads its widgets
 * (-[CBCentralManager isApplicationConnectedToAnyPeripherals:], once the data volume has kept widget state from
 * an earlier boot) and waits for good; SpringBoard asks chronod for its widget extensions while it builds the
 * lock screen (-[CSCoverSheetViewController viewDidLoad] -> CHSWidgetDescriptorProvider) and waits behind it: the
 * Apple logo forever (Pixel 4a, 2026-11-25, every boot of a kept HFS data volume).
 *
 * The replacement returns nil, what the callers get when the connection is gone: "connected to any peripherals?"
 * reads as no. Settings' main page waits the same way (BTSDevicesController init -> -[CBManager sharedPairingAgent]
 * -> sendSyncMsg:args:) until the watchdog kills it, 0x8badf00d (2026-11-25): Preferences is in the list too.
 * carkitd (CarPlay) the same at its start (-[CBManager sharedPairingAgent] -> CBPairingAgent init), and never answers
 * after: Settings' main thread waits on it for good (-[CRPairedVehicleManager syncFetchAllVehiclesWithCompletion:],
 * miatoll, 2026-12-09): carkitd is in the list too.
 *
 * +[CBController controllerInfoWithEndpoint:error:] asks bluetoothd on a connection of its own, not through
 * CBXpcConnection, and waits the same: audiomxd's -[BluetoothBridge getHFPSupportStatus] on its serial queue, for
 * good, and what audiomxd queues behind it (its route discoverer's requests time out, and audiomxd kills itself:
 * figXPC_ServerTimeout_RouteDiscoverer, every ~30 s; no ringtone, keyboard click or haptic, miatoll 2026-12-09).
 * Answered nil with an error, as when bluetoothd is gone: audiomxd is in the list too.
 *
 * Only while there is no Bluetooth: when the kernel has a controller (the service "bluetooth", bt=2) bluetoothd
 * answers, and the request goes to it as before. Asked at each request, not once: the controller comes a minute
 * or more after boot (bt_delay), after chronod starts.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static id (*original)(id, SEL, long, id);

/* the kernel's Bluetooth service is there: bluetoothd has a controller and answers */
static int
controller_there(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("bluetooth"));

	if (service == 0) {
		return 0;
	}
	IOObjectRelease(service);
	return 1;
}

static id
send_sync(id self, SEL sel, long message, id args)
{
	static int told;

	if (original != NULL && controller_there()) {
		return original(self, sel, message, args);
	}
	if (told < 4) {
		told++;
		say("%s: CoreBluetooth's synchronous request %ld answered with nothing: no Bluetooth here\n", getprogname(),
		    message);
	}
	return nil;
}

static id (*original_info)(id, SEL, id, id *);

static id
controller_info(id self, SEL sel, id endpoint, id *error)
{
	static int told;

	if (original_info != NULL && controller_there()) {
		return original_info(self, sel, endpoint, error);
	}
	if (told < 4) {
		told++;
		say("%s: +[CBController controllerInfoWithEndpoint:error:] answered with nothing: no Bluetooth here\n",
		    getprogname());
	}
	if (error != NULL) {
		Class nserror = objc_getClass("NSError");

		*error = nserror == Nil ? nil : ((id (*)(id, SEL, id, long, id))objc_msgSend)((id)nserror,
		    sel_registerName("errorWithDomain:code:userInfo:"), (id)CFSTR("com.hakios.nobt"), 19, nil);
	}
	return nil;
}

/* +[CBController controllerInfoWithEndpoint:error:], where CoreBluetooth has it */
static void
nobt_controller_info(void)
{
	Class controller = objc_getClass("CBController");
	Method method = controller != Nil ? class_getClassMethod(controller, sel_registerName("controllerInfoWithEndpoint:error:")) :
	    NULL;
	const char *types = method != NULL ? method_getTypeEncoding(method) : NULL;

	if (types == NULL || types[0] != '@') {
		return;
	}
	original_info = (id (*)(id, SEL, id, id *))method_setImplementation(method, (IMP)controller_info);
	say("%s: +[CBController controllerInfoWithEndpoint:error:] (%s) answered with nothing at once\n", getprogname(), types);
}

__attribute__((constructor))
static void
nobt_init(void)
{
	Class connection;
	Method method;
	const char *types;

	(void)dlopen("/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth", RTLD_NOW);
	nobt_controller_info();
	connection = objc_getClass("CBXpcConnection");
	method = connection != Nil ? class_getInstanceMethod(connection, sel_registerName("sendSyncMsg:args:")) : NULL;
	types = method != NULL ? method_getTypeEncoding(method) : NULL;
	if (types == NULL || types[0] != '@') {
		say("%s: %s: CoreBluetooth left as it is\n", getprogname(), connection == Nil ? "no CBXpcConnection" :
		    method == NULL ? "CBXpcConnection has no sendSyncMsg:args:" : "sendSyncMsg:args: does not return an object");
		return;
	}
	original = (id (*)(id, SEL, long, id))method_setImplementation(method, (IMP)send_sync);
	say("%s: CoreBluetooth's synchronous requests (%s) answered with nothing at once: bluetoothd never answers here\n",
	    getprogname(), types);
}
