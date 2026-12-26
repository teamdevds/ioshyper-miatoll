/*
 * libhakios-kbfast (2026-12-22): built into Spotlight (inject.conf). The keyboard came up ~2 s after the swipe down to
 * search. Spotlight's main thread, sampled: ~600 ms of it in -[UIKeyboardAutomatic willResume:], which adds the keyboard,
 * lays it out and connects it to the search field again on every wake (didSuspend: took it apart). Leaving both out shows a
 * keyboard without keys. So the same work is done EARLY instead: AFTER_MS after search was closed, while nobody waits,
 * held awake by a background task; the next wake finds it done and leaves it out. Search opened again before that: as iOS
 * does it. Off/on for a comparison: the state of the notification com.hakios.kbfast (256: off, 257: on); without one, MODE.
 * Lines on /dev/console: "hakios-kbfast: ...".
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef MODE
#define MODE    1
#endif
#define AFTER_MS        900

static int token = NOTIFY_TOKEN_INVALID;
static void (*suspend_was)(id, SEL, id), (*resume_was)(id, SEL, id);
static bool ready;              /* the keyboard was put together early and is still so */
static unsigned generation;     /* counts suspensions and wakes: an early round that is out of date does nothing */
static unsigned used, missed;

static void
say(const char *format, unsigned a, unsigned b, unsigned c)
{
	static unsigned said;
	char line[160];

	if (said++ >= 200) {
		return;
	}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);

	snprintf(line, sizeof(line), format, a, b, c);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static bool
on(void)
{
	uint64_t state = 0;

	if (token != NOTIFY_TOKEN_INVALID && notify_get_state(token, &state) == NOTIFY_STATUS_OK && (state & 256) != 0) {
		return (state & 1) != 0;
	}
	return MODE;
}

static id
application(void)
{
	return ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
}

/* -[UIKeyboardAutomatic didSuspend:] (main thread) */
static void
suspend_fn(id self, SEL _cmd, id note)
{
	id app = application();
	unsigned mine = ++generation;

	ready = false;
	suspend_was(self, _cmd, note);
	if (!on() || app == nil) {
		return;
	}
	__block NSUInteger task = 0;
	void (^done)(void) = ^{
		if (task != 0) {
			NSUInteger ended = task;

			task = 0;
			((void (*)(id, SEL, NSUInteger))objc_msgSend)(app, sel_registerName("endBackgroundTask:"), ended);
		}
	};
	task = ((NSUInteger (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("beginBackgroundTaskWithExpirationHandler:"), done);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, AFTER_MS * (int64_t)NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		if (mine == generation) {
			uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

			resume_was(self, sel_registerName("willResume:"), note);
			ready = true;
			say("hakios-kbfast: keyboard put together early in %u ms (used %u, not in time %u)\n",
			    (unsigned)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / NSEC_PER_MSEC), used, missed);
		}
		done();
	});
}

/* -[UIKeyboardAutomatic willResume:] (main thread) */
static void
resume_fn(id self, SEL _cmd, id note)
{
	generation++;
	if (ready) {
		ready = false;
		used++;
		return;
	}
	missed++;
	resume_was(self, _cmd, note);
}

__attribute__((constructor)) static void
start(void)
{
	Class keyboard = objc_getClass("UIKeyboardAutomatic");
	SEL suspend = sel_registerName("didSuspend:"), resume = sel_registerName("willResume:");

	if (keyboard == Nil || !class_respondsToSelector(object_getClass(keyboard), sel_registerName("sharedInstance")) ||
	    class_getInstanceMethod(keyboard, suspend) == NULL || class_getInstanceMethod(keyboard, resume) == NULL) {
		say("hakios-kbfast: not as expected: left alone\n", 0, 0, 0);
		return;
	}
	(void)notify_register_check("com.hakios.kbfast", &token);
	suspend_was = (void (*)(id, SEL, id))class_getMethodImplementation(keyboard, suspend);
	resume_was = (void (*)(id, SEL, id))class_getMethodImplementation(keyboard, resume);
	(void)method_setImplementation(class_getInstanceMethod(keyboard, suspend), (IMP)suspend_fn);
	(void)method_setImplementation(class_getInstanceMethod(keyboard, resume), (IMP)resume_fn);
	say("hakios-kbfast: built in, %u\n", on(), 0, 0);
}
