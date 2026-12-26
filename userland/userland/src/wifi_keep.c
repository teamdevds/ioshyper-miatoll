/*
 * wifi_keep (2026-12-23): iOS lost its saved Wi-Fi networks over a restart: wifid found no usable com.apple.wifi.plist and made
 * a new, empty one (seen after a kernel panic, and once after a clean stop). The passwords stay in the keychain, so
 * the list put back is enough to join again.
 *
 *   wifi_keep boot   from etc/rc, before launchd (libc only, gives up after 4 s): the list missing, damaged or without a
 *                    network while there is a copy with one: the copy put back.
 *   wifi_keep watch  from etc/rc.jobs, for good: asleep until the list or its directory changes. Then: the list flushed to the
 *                    flash and copied. The last network gone while Settings runs: forgotten by the user, the copy is set
 *                    aside. Gone otherwise: put back, wifid started again (twice at most).
 *   wifi_keep count FILE
 *
 * A third argument: a directory in place of / (for tests: nothing is killed then). Notes: /private/var/hakios/wifi-networks.log and the console; never
 * a name or a password. The copy is as private as the list itself: it never leaves the phone.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define KEY             "List of known networks"
#define LIMIT           (4u << 20)
#define MISSING         (-2)
#define DAMAGED         (-1)

static char dir[512], live[600], fresh[600], good[600], good_new[600], bad[600], forgotten[600], notes[600];
static bool testing;

static void
note(const char *format, ...)
{
	char line[300], stamp[32];
	time_t now = time(NULL);
	struct tm tm;
	struct stat st;
	va_list list;
	int fd;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("wifi_keep: %s\n", line);
	fflush(stdout);
	strftime(stamp, sizeof(stamp), "%F %T", localtime_r(&now, &tm));
	fd = open(notes, O_WRONLY | O_CREAT | O_APPEND | (stat(notes, &st) == 0 && st.st_size > 200000 ? O_TRUNC : 0), 0600);
	if (fd >= 0) {
		dprintf(fd, "%s %s\n", stamp, line);
		close(fd);
	}
}

static uint8_t *
take(const char *path, size_t *size)
{
	struct stat st;
	uint8_t *data = NULL;
	int fd = open(path, O_RDONLY);

	*size = 0;
	if (fd < 0) {
		return NULL;
	}
	if (fstat(fd, &st) == 0 && st.st_size >= 0 && st.st_size <= LIMIT && (data = malloc((size_t)st.st_size + 1)) != NULL) {
		if (read(fd, data, (size_t)st.st_size) == st.st_size) {
			*size = (size_t)st.st_size;
		} else {
			free(data);
			data = NULL;
		}
	}
	close(fd);
	return data;
}

static uint64_t
number(const uint8_t *at, unsigned bytes)
{
	uint64_t value = 0;

	while (bytes-- > 0) {
		value = value << 8 | *at++;
	}
	return value;
}

struct plist { const uint8_t *data; size_t size; uint64_t objects, table; unsigned offset_bytes, ref_bytes; };

/* object N: its kind (the marker's high half), its count and where its contents begin */
static bool
object(const struct plist *p, uint64_t n, unsigned *kind, uint64_t *count, uint64_t *body)
{
	uint64_t at;

	if (n >= p->objects) {
		return false;
	}
	at = number(p->data + p->table + n * p->offset_bytes, p->offset_bytes);
	if (at < 8 || at >= p->table) {
		return false;
	}
	*kind = p->data[at] >> 4;
	*count = p->data[at] & 15;
	*body = at + 1;
	if (*count == 15 && *kind >= 4) {       /* the count is an integer of its own */
		unsigned bytes;

		if (*body >= p->table || p->data[*body] >> 4 != 1 || (bytes = 1u << (p->data[*body] & 15)) > 8 || *body + 1 + bytes > p->table) {
			return false;
		}
		*count = number(p->data + *body + 1, bytes);
		*body += 1 + bytes;
	}
	return *count <= p->size;
}

/* the networks in the list at PATH, MISSING or DAMAGED. A plist that is not binary is nothing we know: 1 = left alone */
static int
known(const char *path, size_t *size)
{
	struct plist p;
	const uint8_t *t;
	unsigned kind;
	uint64_t count, body, top;
	int result = DAMAGED;
	uint8_t *data = take(path, size);

	if (data == NULL) {
		return errno == ENOENT ? MISSING : DAMAGED;
	}
	if (*size > 5 && memcmp(data, "<?xml", 5) == 0) {
		free(data);
		return 1;
	}
	if (*size < 41 || memcmp(data, "bplist00", 8) != 0) {
		goto out;
	}
	t = data + *size - 32;
	p = (struct plist){ data, *size, number(t + 8, 8), number(t + 24, 8), t[6], t[7] };
	top = number(t + 16, 8);
	if (p.offset_bytes < 1 || p.offset_bytes > 8 || p.ref_bytes < 1 || p.ref_bytes > 8 || p.objects > *size || p.table >= *size - 32 ||
	    p.objects * p.offset_bytes > *size - 32 - p.table || !object(&p, top, &kind, &count, &body) || kind != 13 ||
	    body + 2 * count * p.ref_bytes > p.table) {
		goto out;
	}
	result = 0;
	for (uint64_t i = 0; i < count; i++) {
		unsigned k;
		uint64_t n, b;

		if (!object(&p, number(data + body + i * p.ref_bytes, p.ref_bytes), &k, &n, &b) || b + n > p.table) {
			result = DAMAGED;
			break;
		}
		if (k == 5 && n == strlen(KEY) && memcmp(data + b, KEY, n) == 0) {
			if (!object(&p, number(data + body + (count + i) * p.ref_bytes, p.ref_bytes), &k, &n, &b)) {
				result = DAMAGED;
			} else if (k == 10) {
				result = (int)n;
			}
			break;
		}
	}
out:
	free(data);
	return result;
}

static bool
flush(const char *path)
{
	int fd = open(path, O_RDONLY);
	bool done = fd >= 0 && (fcntl(fd, F_FULLFSYNC) == 0 || fsync(fd) == 0);

	if (fd >= 0) {
		close(fd);
	}
	return done;
}

/* FROM to TO by way of a new file and a rename, on the flash when this returns */
static bool
copy(const char *from, const char *by_way_of, const char *to, mode_t mode)
{
	size_t size;
	uint8_t *data = take(from, &size);
	int fd = data != NULL ? open(by_way_of, O_WRONLY | O_CREAT | O_TRUNC, mode) : -1;
	bool done = fd >= 0 && write(fd, data, size) == (ssize_t)size && fchmod(fd, mode) == 0 && (fcntl(fd, F_FULLFSYNC) == 0 || fsync(fd) == 0);

	if (fd >= 0) {
		close(fd);
	}
	free(data);
	if (!done || rename(by_way_of, to) != 0) {
		unlink(by_way_of);
		return false;
	}
	return true;
}

static bool
same(const char *a, const char *b)
{
	size_t na, nb;
	uint8_t *da = take(a, &na), *db = take(b, &nb);
	bool is = da != NULL && db != NULL && na == nb && memcmp(da, db, na) == 0;

	free(da);
	free(db);
	return is;
}

static pid_t
process(const char *name)
{
	int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t size = 0;
	struct kinfo_proc *all;
	pid_t found = 0;

	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || (all = malloc(size += size / 4)) == NULL) {
		return 0;
	}
	if (sysctl(mib, 3, all, &size, NULL, 0) == 0) {
		for (size_t i = 0; i < size / sizeof(*all); i++) {
			if (strcmp(all[i].kp_proc.p_comm, name) == 0) {
				found = all[i].kp_proc.p_pid;
			}
		}
	}
	free(all);
	return found;
}

static const char *
words(int networks)
{
	static char text[2][24];
	static unsigned turn;
	char *t = text[turn++ & 1];

	snprintf(t, sizeof(text[0]), networks == MISSING ? "missing" : networks == DAMAGED ? "DAMAGED" : "%d networks", networks);
	return t;
}

static bool
put_back(int was)
{
	if (was == DAMAGED) {
		(void)copy(live, good_new, bad, 0600);  /* to look into */
	}
	return copy(good, fresh, live, 0644) && flush(dir);
}

static int
boot(void)
{
	size_t size, saved;
	int now = known(live, &size), then = known(good, &saved);

	if (now < 1 && then > 0) {
		note("boot: the list is %s (%zu bytes), the copy has %s: %s", words(now), size, words(then), put_back(now) ? "PUT BACK" : "could not put it back");
	} else {
		note("boot: the list is fine or never was: %s (%zu bytes), the copy %s", words(now), size, words(then));
	}
	return 0;
}

static int
watch(void)
{
	int queue = kqueue(), fd = open(dir, O_RDONLY), file = -1, last;
	unsigned repairs = 0;
	time_t saved_at = 0;
	size_t size;
	struct kevent change, event;

	EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND, 0, NULL);
	if (queue < 0 || fd < 0 || kevent(queue, &change, 1, NULL, 0, NULL) != 0) {
		note("watch: no watching: errno %d", errno);
		return 1;
	}
	last = known(good, &size);
	for (bool pending = true;;) {
		struct timespec wait = { 60, 0 };
		int now;

		if (!pending || time(NULL) - saved_at < 60) {
			(void)kevent(queue, NULL, 0, &event, 1, pending ? &wait : NULL);
		}
		sleep(2);                               /* several writes at once are one change */
		/* the file as well, for a write in place: it may be another one by now. Before it is read: no change goes unseen */
		if (file >= 0) {
			close(file);
		}
		if ((file = open(live, O_RDONLY)) >= 0) {
			EV_SET(&change, file, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND, 0, NULL);
			(void)kevent(queue, &change, 1, NULL, 0, NULL);
		}
		now = known(live, &size);
		if (now > 0) {
			if (!same(live, good)) {
				if (now != last || time(NULL) - saved_at >= 60) {
					bool done = flush(live) && flush(dir) && copy(live, good_new, good, 0600);

					if (now != last || !done) {
						note("watch: %s (%zu bytes) %s", words(now), size, done ? "saved" : "could NOT be saved");
					}
					saved_at = time(NULL);
					last = now;
					pending = false;
				} else {
					pending = true;
				}
			} else {
				pending = false;
				last = now;
			}
			continue;
		}
		pending = false;
		if (known(good, &size) < 1) {
			continue;
		}
		sleep(1);
		if ((now = known(live, &size)) > 0) {
			pending = true;
			continue;
		}
		if (now == 0 && process("Preferences") != 0) {
			note("watch: the last network was removed while Settings runs: the user's own doing, the copy set aside");
			(void)rename(good, forgotten);
			last = 0;
		} else if (repairs < 2) {
			pid_t wifid = process("wifid");
			bool done = put_back(now);

			repairs++;
			note("watch: the list became %s (%zu bytes): %s, wifid was %d", words(now), size, done ? "PUT BACK" : "could not put it back", wifid);
			if (done && wifid > 1 && !testing) {
				kill(wifid, SIGKILL);
			}
		} else {
			note("watch: the list became %s again: left so", words(now));
			last = now;
		}
	}
}

int
main(int argc, char **argv)
{
	const char *root = argc > 2 ? argv[2] : "";
	size_t size;

	if (argc > 2 && strcmp(argv[1], "count") == 0) {
		printf("%d\n", known(argv[2], &size));
		return 0;
	}
	testing = argc > 2;
	snprintf(dir, sizeof(dir), "%s/private/var/preferences/SystemConfiguration", root);
	snprintf(live, sizeof(live), "%s/com.apple.wifi.plist", dir);
	snprintf(fresh, sizeof(fresh), "%s/com.apple.wifi.plist.kept", dir);
	snprintf(good, sizeof(good), "%s/private/var/hakios/wifi-networks.good", root);
	snprintf(good_new, sizeof(good_new), "%s/private/var/hakios/wifi-networks.new", root);
	snprintf(bad, sizeof(bad), "%s/private/var/hakios/wifi-networks.bad", root);
	snprintf(forgotten, sizeof(forgotten), "%s/private/var/hakios/wifi-networks.forgotten", root);
	snprintf(notes, sizeof(notes), "%s/private/var/hakios/wifi-networks.log", root);
	if (argc > 1 && strcmp(argv[1], "boot") == 0) {
		alarm(4);                               /* never the reason a phone does not start */
		return boot();
	}
	if (argc > 1 && strcmp(argv[1], "watch") == 0) {
		return watch();
	}
	fprintf(stderr, "usage: wifi_keep boot|watch [ROOT] | count FILE\n");
	return 2;
}
