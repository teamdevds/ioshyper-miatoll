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
 */
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <os/log.h>

static volatile int hooked;

static id
no_dns_agent(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return nil;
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
	if (!hooked) {
		/* (after the image's classes are registered: not from inside dyld's callback) */
		dispatch_async(dispatch_get_main_queue(), ^{ try_hook(); });
	}
}

__attribute__((constructor)) static void
mailfix_init(void)
{
	try_hook();
	if (!hooked) {
		os_log(OS_LOG_DEFAULT, "hakios-mailfix: PrivacyProxyClient not loaded yet; hooking when it is");
		_dyld_register_func_for_add_image(image_added);
	}
}
