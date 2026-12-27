/*
 * libhakios-mailfix.dylib (2026-12-20), inserted into maild (etc/inject.conf).
 *
 * Mail checks every new message's DKIM signature before it saves it (EDMessageAuthenticator
 * persistenceWillAddNewMessages -> ECDKIMVerifier -> ECDNSClient _txtRecordsForDomain:). To look up the
 * sender's key, ECDNSClient first asks networkserviceproxy for its DNS agent (+[PrivacyProxyClient
 * dnsAgentUUID] -> -[NSPServerClient getAgentUUIDForType:], a synchronous XPC call with no timeout,
 * inside a dispatch_once). On this port networkserviceproxy never answers, so the first message's check
 * waits forever and no message is ever saved: Mail signs in, lists the folders, fetches the headers and
 * shows nothing.
 *
 * Here dnsAgentUUID answers nil (no privacy-proxy agent, as on a phone where Private Relay is off): the
 * TXT lookup goes to the ordinary resolver. Nothing else of networkserviceproxy is touched.
 *
 * And (2026-12-27) the attaching of Mail's second database, tried again. maild opens "Envelope Index" and
 * attaches "Protected Index" to each connection (-[EDPersistenceDatabaseConnection
 * attachProtectedDatabaseWithName:url:error:], an ATTACH DATABASE). Its connections are told to wait for a
 * lock without end (sqlite3_busy_timeout of 0x7fffffff), yet in the crowded second minute of about one start
 * in six the ATTACH came back SQLITE_BUSY at once, and -[MFPersistenceDatabaseConnection_iOS
 * _handleBusyError] ends maild for it (assertion "SQLITE_BUSY"). An ATTACH that failed has attached nothing,
 * so it is asked again, for ATTACH_WAIT_MS at most; after that the failure goes on as before. The lock
 * is maild's own: another of its threads repairing the write-ahead log of "Envelope Index" (seen to take more
 * than a minute), its small reads waiting in line behind every other read of the flash.
 */
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int hooked;

static id
no_dns_agent(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return nil;
}

#define ATTACH_WAIT_MS  30000
#define ATTACH_STEP_MS  50

typedef signed char (*attach_fn)(id, SEL, id, id, id *);
static attach_fn attach_was;
static volatile int attach_hooked;

static uint64_t
now_ms(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
}

/* SQLite's own error, and "busy" of any kind (the low byte is the kind, the rest which lock) */
static long
busy_code(id error)
{
	id domain;
	const char *name;
	long code;

	if (error == nil) {
		return 0;
	}
	code = ((long (*)(id, SEL))objc_msgSend)(error, sel_registerName("code"));
	domain = ((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("domain"));
	name = domain == nil ? NULL : ((const char *(*)(id, SEL))objc_msgSend)(domain, sel_registerName("UTF8String"));
	return (code & 0xff) == 5 && name != NULL && strcmp(name, "EFSQLiteErrorDomain") == 0 ? code : 0;
}

static signed char
attach_again(id self, SEL cmd, id name, id url, id *error)
{
	id mine = nil;
	id *out = error != NULL ? error : &mine;
	const uint64_t start = now_ms();
	signed char ok = attach_was(self, cmd, name, url, out);
	long first;
	unsigned tries = 1;

	if (ok || (first = busy_code(*out)) == 0) {
		return ok;
	}
	fprintf(stderr, "hakios-mailfix: the protected database is busy (code %ld); asking again\n", first);
	while (!ok && now_ms() - start < ATTACH_WAIT_MS) {
		usleep(ATTACH_STEP_MS * 1000);
		*out = nil;
		ok = attach_was(self, cmd, name, url, out);
		tries++;
		if (!ok && busy_code(*out) == 0) {
			break;                  /* another failure: it goes on as it is */
		}
	}
	fprintf(stderr, "hakios-mailfix: %s after %u tries, %llu ms\n", ok ? "attached" : "still not attached", tries,
	    (unsigned long long)(now_ms() - start));
	return ok;
}

static void
try_hook_attach(void)
{
	Class c;
	Method m;

	if (attach_hooked || (c = objc_getClass("EDPersistenceDatabaseConnection")) == Nil ||
	    (m = class_getInstanceMethod(c, sel_registerName("attachProtectedDatabaseWithName:url:error:"))) == NULL) {
		return;
	}
	attach_hooked = 1;
	attach_was = (attach_fn)method_getImplementation(m);
	method_setImplementation(m, (IMP)attach_again);
	fprintf(stderr, "hakios-mailfix: a busy protected database is asked for again\n");
}

static void
try_hook(void)
{
	Class c;
	Method m;

	if (hooked) {
		return;
	}
	if ((c = objc_getClass("PrivacyProxyClient")) == Nil ||
	    (m = class_getClassMethod(c, sel_registerName("dnsAgentUUID"))) == NULL) {
		return;
	}
	method_setImplementation(m, (IMP)no_dns_agent);
	hooked = 1;
	os_log(OS_LOG_DEFAULT, "hakios-mailfix: +[PrivacyProxyClient dnsAgentUUID] answers nil (DKIM lookups use the plain resolver)");
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh; (void)slide;
	if (!hooked || !attach_hooked) {
		/* (after the image's classes are registered: not from inside dyld's callback) */
		dispatch_async(dispatch_get_main_queue(), ^{ try_hook(); try_hook_attach(); });
	}
}

__attribute__((constructor)) static void
mailfix_init(void)
{
	try_hook();
	try_hook_attach();
	if (!hooked || !attach_hooked) {
		os_log(OS_LOG_DEFAULT, "hakios-mailfix: PrivacyProxyClient not loaded yet; hooking when it is");
		_dyld_register_func_for_add_image(image_added);
	}
}
