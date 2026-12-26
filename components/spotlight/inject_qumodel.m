/*
 * libhakios-qumodel (2026-12-22): built into Spotlight (inject.conf).
 *
 * Typing in search kept a whole core busy. QueryUnderstanding's QUModelFactory loads its language model (U2OwlModel: the
 * U2 head through Core ML, about 5 s of CPU here, and CDM's embedding service). The embedding service fails on this phone
 * (CDMServiceCenter error 1), so the whole model is thrown away, and the next keystroke's request starts the same load
 * again within 10 ms -- for as long as somebody types. Spotlight never gets the model and uses its plain parser instead.
 * Closing search ("Cooldown QU model" -> -releaseModel) also clears the factory's error, so every opening of search
 * started the load again, just while the keyboard was to come up.
 * Here: once a load has failed, requests are answered at once with what a load that takes too long answers (no model),
 * for RETRY_SECONDS, kept in Spotlight's own preferences (closing search, a new Spotlight and a restart do not forget
 * it); then one load goes through to try again. A model that did load is not touched, and clears the record.
 * Lines on /dev/console: "hakios-qumodel: ...".
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RETRY_SECONDS   (7 * 24 * 3600)
#define FAILED_KEY      @"HakiosQUModelFailedAt"

static id (*get_was)(id, SEL, id, unsigned int);
static void (*release_was)(id, SEL);
static void (*set_error_was)(id, SEL, id);
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static double failed_at;        /* seconds since 1970, 0: no failure being waited out */

static void
say(const char *line)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);

	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static void
failed(const char *where)
{
	double now = [NSDate date].timeIntervalSince1970;
	bool first;

	os_unfair_lock_lock(&lock);
	first = failed_at == 0;
	if (first) {
		failed_at = now;
	}
	os_unfair_lock_unlock(&lock);
	if (first) {
		char line[160];

		[NSUserDefaults.standardUserDefaults setDouble:now forKey:FAILED_KEY];
		snprintf(line, sizeof(line), "hakios-qumodel: the query model did not load (%s): not tried again for 7 days\n", where);
		say(line);
	}
}

static id
error_of(id factory)
{
	return ((id (*)(id, SEL))objc_msgSend)(factory, sel_registerName("loadError"));
}

/* -[QUModelFactory getModelForLocale:withTimeoutMS:] */
static id
get_fn(id self, SEL _cmd, id locale, unsigned int ms)
{
	if (((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("modelLoaded"))) {
		bool had;

		os_unfair_lock_lock(&lock);
		had = failed_at != 0;
		failed_at = 0;
		os_unfair_lock_unlock(&lock);
		if (had) {
			[NSUserDefaults.standardUserDefaults removeObjectForKey:FAILED_KEY];
			say("hakios-qumodel: the query model is loaded\n");
		}
		return get_was(self, _cmd, locale, ms);
	}
	if (error_of(self) != nil) {
		failed("seen by a request");
	}

	double age;
	bool answer_here, again = false;

	os_unfair_lock_lock(&lock);
	age = [NSDate date].timeIntervalSince1970 - failed_at;
	answer_here = failed_at != 0 && age >= 0 && age < RETRY_SECONDS;
	if (failed_at != 0 && !answer_here) {
		failed_at = 0;
		again = true;
	}
	os_unfair_lock_unlock(&lock);
	if (again) {
		say("hakios-qumodel: trying the query model again\n");
	}
	return answer_here ? nil : get_was(self, _cmd, locale, ms);
}

/* -[QUModelFactory releaseModel] (search closes): the error is gone after it */
static void
release_fn(id self, SEL _cmd)
{
	if (error_of(self) != nil) {
		failed("seen as search closed");
	}
	release_was(self, _cmd);
}

/* -[QUModelFactory setLoadError:] */
static void
set_error_fn(id self, SEL _cmd, id error)
{
	if (error != nil) {
		failed("told by the factory");
	}
	set_error_was(self, _cmd, error);
}

static IMP
swap(Class class, const char *name, IMP to)
{
	Method method = class_getInstanceMethod(class, sel_registerName(name));

	return method != NULL ? method_setImplementation(method, to) : NULL;
}

__attribute__((constructor)) static void
start(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/QueryUnderstanding.framework/QueryUnderstanding", RTLD_LAZY);

	Class factory = objc_getClass("QUModelFactory");
	static const char *const needed[] = { "getModelForLocale:withTimeoutMS:", "modelLoaded", "loadError", "setLoadError:",
	    "releaseModel" };

	for (unsigned i = 0; i < sizeof(needed) / sizeof(needed[0]); i++) {
		if (factory == Nil || class_getInstanceMethod(factory, sel_registerName(needed[i])) == NULL) {
			say("hakios-qumodel: QUModelFactory is not as expected: left alone\n");
			return;
		}
	}
	failed_at = [NSUserDefaults.standardUserDefaults doubleForKey:FAILED_KEY];
	get_was = (id (*)(id, SEL, id, unsigned int))class_getMethodImplementation(factory, sel_registerName(needed[0]));
	release_was = (void (*)(id, SEL))class_getMethodImplementation(factory, sel_registerName(needed[4]));
	set_error_was = (void (*)(id, SEL, id))class_getMethodImplementation(factory, sel_registerName(needed[3]));
	(void)swap(factory, needed[0], (IMP)get_fn);
	(void)swap(factory, needed[4], (IMP)release_fn);
	(void)swap(factory, needed[3], (IMP)set_error_fn);
	say(failed_at != 0 ? "hakios-qumodel: built in (an earlier failure is remembered)\n" : "hakios-qumodel: built in\n");
}
