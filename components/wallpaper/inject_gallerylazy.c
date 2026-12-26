/*
 * libhakios-gallerylazy, PosterBoard only (24A437). Two things of the gallery inject_poster.c has PosterBoard lay out itself
 * (PBFBasicPosterGalleryLayoutProvider):
 *  1. "Add New Wallpaper" closed itself, and PosterBoard aborted once in every start: the layout makes an NSBundle for each
 *     poster extension, one of them has no URL here, and -[NSBundle _initUniqueWithURL:options:] throws on nil. A nil URL is
 *     given a nil bundle.
 *  2. With that alone every start drew the whole gallery (Mercury: 17 s of processor, 206 MB). The layout asked for before a
 *     gallery is on the screen waits until one is.
 */
#include <Block.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

typedef id (*init_fn)(id, SEL, id, unsigned long);
typedef void (*fetch_fn)(id, SEL, id);
typedef void (*load_fn)(id, SEL);
static init_fn original_init;
static fetch_fn original_fetch;
static load_fn original_load;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool wanted;                     /* a gallery was opened: everything goes through from then on */
static struct { id provider, completion; } held[16];
static unsigned held_count;

static void
say(const char *text)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		(void)write(fd, text, strlen(text));
		close(fd);
	}
}

static id
init_with_url(id self, SEL selector, id url, unsigned long options)
{
	static int told;

	if (url == nil) {
		if (told++ < 3) {
			say("hakios: PosterBoard: a bundle from a nil URL given nil, not an exception\n");
		}
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
		return nil;
	}
	return original_init(self, selector, url, options);
}

static void
fetch(id self, SEL selector, id completion)
{
	bool hold = false;

	pthread_mutex_lock(&lock);
	if (!wanted && completion != nil && held_count < sizeof(held) / sizeof(held[0])) {
		held[held_count].provider = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("retain"));
		held[held_count].completion = (id)_Block_copy((const void *)completion);
		held_count++;
		hold = true;
	}
	pthread_mutex_unlock(&lock);
	if (hold) {
		say("hakios: PosterBoard: gallery: the layout waits until a gallery is opened\n");
		return;
	}
	original_fetch(self, selector, completion);
}

static void
gallery_loads(id self, SEL selector)
{
	SEL fetch_sel = sel_registerName("fetchGalleryLayoutWithCompletion:");
	unsigned n;

	pthread_mutex_lock(&lock);
	wanted = true;
	n = held_count;
	held_count = 0;
	pthread_mutex_unlock(&lock);
	original_load(self, selector);
	if (n > 0) {
		say("hakios: PosterBoard: gallery: opened, the layout is made now\n");
	}
	/* (nothing is added to held[] once wanted is set) */
	for (unsigned i = 0; i < n; i++) {
		original_fetch(held[i].provider, fetch_sel, held[i].completion);
		_Block_release((const void *)held[i].completion);
		((void (*)(id, SEL))objc_msgSend)(held[i].provider, sel_registerName("release"));
	}
}

static Method
method(const char *class_name, const char *selector)
{
	Class c = objc_getClass(class_name);

	return c != Nil ? class_getInstanceMethod(c, sel_registerName(selector)) : NULL;
}

__attribute__((constructor)) static void
start(void)
{
	Method init = method("NSBundle", "_initUniqueWithURL:options:");
	Method load = method("PBFPosterGalleryViewController", "viewDidLoad");
	Method get = method("PBFBasicPosterGalleryLayoutProvider", "fetchGalleryLayoutWithCompletion:");

	if (init != NULL) {
		original_init = (init_fn)method_getImplementation(init);
		(void)method_setImplementation(init, (IMP)init_with_url);
	}
	/* held only where the opening can be seen: the class's own viewDidLoad, not UIViewController's */
	if (load != NULL && get != NULL && load != method("UIViewController", "viewDidLoad")) {
		original_load = (load_fn)method_getImplementation(load);
		original_fetch = (fetch_fn)method_getImplementation(get);
		(void)method_setImplementation(load, (IMP)gallery_loads);
		(void)method_setImplementation(get, (IMP)fetch);
		say("hakios: PosterBoard: gallery: laid out only when opened\n");
	} else {
		say("hakios: PosterBoard: gallery: laid out at every start (classes not as expected)\n");
	}
}
