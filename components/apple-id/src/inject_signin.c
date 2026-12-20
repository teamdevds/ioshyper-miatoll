/*
 * libhakios-signin.dylib: Apple ID sign-in's keychain writes, in akd and accountsd.
 *
 * Sign-in stores ~20 GrandSlam tokens in the keychain. One of them (com.apple.gs.icloud.storage.buy) is
 * stored with a SecAccessControl, or in the passcode-only class kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly.
 * Both need keys the Secure Enclave derives from a real passcode; this phone has neither, so securityd answers
 * errSecAuthFailed (-25293) and akd treats that one failure as fatal: the account is signed out again and the
 * user sees "Could Not Sign In". Here, only in akd and accountsd, such an item is stored in the passcode-free
 * this-device-only class (kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly) instead: the same confinement to this
 * device, wrapped with the device key our keybag provides. Every other keychain call passes through untouched.
 *
 * (The approach is components/apple-id/src/inject_kc.c's, which needs CydiaSubstrate from a jailbreak prefix and
 * carries a developer's proxy and log sink; this phone has no Substrate, so the two functions are patched here
 * directly: a jump to ours put over their first four instructions, which a trampoline below repeats. The shared
 * cache's page becomes a private writable copy (VM_PROT_COPY), as libhakios-timebase and libhakios-weather do.)
 *
 * Log: /private/var/hakios/signin.log, and standard error.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int OSStatus;
extern OSStatus SecItemAdd(CFDictionaryRef attributes, CFTypeRef *result);
extern OSStatus SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attributesToUpdate);
extern OSStatus SecItemDelete(CFDictionaryRef query);
extern const CFStringRef kSecAttrAccessible;
extern const CFStringRef kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly;
extern const CFStringRef kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
extern const CFStringRef kSecAttrAccessControl;
extern const CFStringRef kSecClass;
extern const CFStringRef kSecClassGenericPassword;
extern const CFStringRef kSecAttrService;
extern const CFStringRef kSecAttrAccount;
extern const CFStringRef kSecValueData;
typedef const struct __SecAccessControl *SecAccessControlRef;
extern SecAccessControlRef SecAccessControlCreateWithFlags(CFAllocatorRef, CFTypeRef, uint32_t, CFErrorRef *);

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int n, fd;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
	fd = open("/private/var/hakios/signin.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd < 0) {
		/* a sandboxed daemon (akd): its own temporary directory, which its profile lets it write */
		char tmp[512];
		size_t k = confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof(tmp) - 24);

		if (k > 0 && k < sizeof(tmp) - 24) {
			strcat(tmp, "hakios-signin.log");
			fd = open(tmp, O_WRONLY | O_CREAT | O_APPEND, 0644);
		}
	}
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* ------------------------------------------------------------------ the rewrite */

static int rewrites;

/* A copy of dict with the class it cannot have here replaced, or NULL to leave the call as it is. Caller releases. */
static CFDictionaryRef
downgrade(CFDictionaryRef dict)
{
	CFTypeRef accessible, control;
	CFMutableDictionaryRef copy;

	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	control = CFDictionaryGetValue(dict, kSecAttrAccessControl);
	accessible = CFDictionaryGetValue(dict, kSecAttrAccessible);
	if (control == NULL && !(accessible != NULL && CFGetTypeID(accessible) == CFStringGetTypeID() &&
	    CFEqual(accessible, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly))) {
		return NULL;
	}
	copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
	if (copy == NULL) {
		return NULL;
	}
	CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
	CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
	rewrites++;
	say("hakios: signin: %s -> AfterFirstUnlockThisDeviceOnly\n", control != NULL ? "access control" : "passcode-only class");
	return copy;
}

static OSStatus (*orig_add)(CFDictionaryRef, CFTypeRef *);
static OSStatus (*orig_update)(CFDictionaryRef, CFDictionaryRef);

static OSStatus
hooked_add(CFDictionaryRef attributes, CFTypeRef *result)
{
	CFDictionaryRef fixed = downgrade(attributes);
	OSStatus status = orig_add(fixed != NULL ? fixed : attributes, result);

	if (fixed != NULL) {
		say("hakios: signin: SecItemAdd (rewritten) = %d\n", (int)status);
		CFRelease(fixed);
	}
	return status;
}

static OSStatus
hooked_update(CFDictionaryRef query, CFDictionaryRef attributes)
{
	CFDictionaryRef fixed = downgrade(attributes);
	OSStatus status = orig_update(query, fixed != NULL ? fixed : attributes);

	if (fixed != NULL) {
		say("hakios: signin: SecItemUpdate (rewritten) = %d\n", (int)status);
		CFRelease(fixed);
	}
	return status;
}

/* ------------------------------------------------------------------ the patch */

/*
 * The trampolines are code of this library, assembled here: the four instructions each function starts with (read
 * from iOS 27.2's shared cache: pacibsp; sub sp; stp; stp -- none of them depends on where it runs), then a jump to
 * the function's fifth instruction, whose address is filled in at run time (data, not code: a page of our own code,
 * once written, is not signed any more and must not run). patch() checks the four words before it changes anything.
 */
uint64_t hk_signin_back_add, hk_signin_back_update;
extern OSStatus hk_signin_tramp_add(CFDictionaryRef, CFTypeRef *);
extern OSStatus hk_signin_tramp_update(CFDictionaryRef, CFDictionaryRef);
static const uint32_t prologue_add[4] = { 0xd503237f, 0xd10303ff, 0xa9085ff8, 0xa90957f6 };
static const uint32_t prologue_update[4] = { 0xd503237f, 0xd101c3ff, 0xa90457f6, 0xa9054ff4 };

__asm__(
	".text\n"
	".p2align 2\n"
	".globl _hk_signin_tramp_add\n"
	".private_extern _hk_signin_tramp_add\n"
	"_hk_signin_tramp_add:\n"
	"	.word 0xd503237f, 0xd10303ff, 0xa9085ff8, 0xa90957f6\n"
	"	adrp x16, _hk_signin_back_add@PAGE\n"
	"	ldr x16, [x16, _hk_signin_back_add@PAGEOFF]\n"
	"	br x16\n"
	".p2align 2\n"
	".globl _hk_signin_tramp_update\n"
	".private_extern _hk_signin_tramp_update\n"
	"_hk_signin_tramp_update:\n"
	"	.word 0xd503237f, 0xd101c3ff, 0xa90457f6, 0xa9054ff4\n"
	"	adrp x16, _hk_signin_back_update@PAGE\n"
	"	ldr x16, [x16, _hk_signin_back_update@PAGEOFF]\n"
	"	br x16\n");

/* Write n bytes at `at` (the shared cache's code), through a private writable copy of its page; then executable again. */
static bool
poke(void *at, const void *bytes, size_t n)
{
	vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t len = (((vm_address_t)at + n + vm_page_size - 1) & ~(vm_address_t)(vm_page_size - 1)) - page;

	if (vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	memcpy(at, bytes, n);
	(void)vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, n);
	return true;
}

/* target's entry made a jump to replacement; *back = where the trampoline goes on (the fifth instruction). */
static bool
patch(const char *name, void *target_fn, void *replacement_fn, const uint32_t expect[4], uint64_t *back)
{
	uint32_t *target = (uint32_t *)ptrauth_strip(target_fn, ptrauth_key_function_pointer);
	uint64_t replacement = (uint64_t)ptrauth_strip(replacement_fn, ptrauth_key_function_pointer);
	uint32_t j[4];

	if (memcmp(target, expect, 16) != 0) {
		say("hakios: signin: %s at %p starts %08x %08x %08x %08x, not the expected: not patched\n", name, (void *)target,
		    target[0], target[1], target[2], target[3]);
		return false;
	}
	*back = (uint64_t)(uintptr_t)(target + 4);
	j[0] = 0x58000050;                     /* ldr x16, #8 */
	j[1] = 0xd61f0200;                     /* br x16 */
	memcpy(&j[2], &replacement, 8);
	if (!poke(target, j, sizeof(j))) {
		say("hakios: signin: %s at %p: page not writable\n", name, (void *)target);
		return false;
	}
	say("hakios: signin: %s at %p patched\n", name, (void *)target);
	return true;
}

/* The case that fails without us: an item with a SecAccessControl. Stored and deleted again. */
static void
self_test(void)
{
	CFErrorRef err = NULL;
	SecAccessControlRef ac = SecAccessControlCreateWithFlags(NULL, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, 0, &err);
	CFMutableDictionaryRef q = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	static const uint8_t one = 1;
	CFDataRef data = CFDataCreate(NULL, &one, 1);
	int before = rewrites;
	OSStatus add, del;

	if (ac == NULL || q == NULL || data == NULL) {
		say("hakios: signin: self-test not run\n");
		return;
	}
	CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
	CFDictionarySetValue(q, kSecAttrService, CFSTR("hakios.signin.selftest"));
	CFDictionarySetValue(q, kSecAttrAccount, CFSTR("selftest"));
	CFDictionarySetValue(q, kSecAttrAccessControl, ac);
	CFDictionarySetValue(q, kSecValueData, data);
	add = SecItemAdd(q, NULL);
	CFDictionaryRemoveValue(q, kSecValueData);
	CFDictionaryRemoveValue(q, kSecAttrAccessControl);
	del = SecItemDelete(q);
	say("hakios: signin: self-test: access-control item add=%d delete=%d, rewritten=%s\n", (int)add, (int)del,
	    rewrites > before ? "yes" : "NO");
	CFRelease(q);
	CFRelease(ac);
	CFRelease(data);
}

__attribute__((constructor)) static void
start(void)
{
	const char *name = getprogname();

	if (name == NULL || (strcmp(name, "akd") != 0 && strcmp(name, "accountsd") != 0)) {
		return;
	}
	orig_add = hk_signin_tramp_add;
	orig_update = hk_signin_tramp_update;
	bool a = patch("SecItemAdd", (void *)SecItemAdd, (void *)hooked_add, prologue_add, &hk_signin_back_add);
	bool u = patch("SecItemUpdate", (void *)SecItemUpdate, (void *)hooked_update, prologue_update, &hk_signin_back_update);

	say("hakios: signin: loaded in %s (pid %d): SecItemAdd %s, SecItemUpdate %s\n", name, (int)getpid(),
	    a ? "patched" : "NOT patched", u ? "patched" : "NOT patched");
	if (a && strcmp(name, "akd") == 0) {
		self_test();
	}
}
