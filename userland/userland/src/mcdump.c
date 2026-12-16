/*
 * mcdump: Metal's compiled shaders, off a running phone through the kernel's log (no network, nothing written).
 *   mcdump [SECONDS]   wait, then: every file under /private/var whose path names "metal" -> "mc: f SIZE PATH";
 *                      the contents of each *.stage file -> "mc: z NAME SIZE", "mc: d BASE64(zlib)" lines, "mc: e NAME".
 * The PC side (hakios-run/tools/mcseed.py) puts the stages back together, for the image's seed directory.
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static unsigned long long total, stages, stageBytes, files;

static void dump(const char *path, const char *name, off_t size)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0 || size <= 0 || size > (64 << 20)) {
		if (fd >= 0) close(fd);
		return;
	}
	unsigned char *raw = malloc(size);
	uLongf zn = compressBound(size);
	unsigned char *z = malloc(zn);
	ssize_t got = 0, r;
	while (got < size && (r = read(fd, raw + got, size - got)) > 0) {
		got += r;
	}
	close(fd);
	if (got != size || compress2(z, &zn, raw, size, 9) != Z_OK) {
		free(raw);
		free(z);
		return;
	}
	char out[100];
	printf("mc: z %s %lld\n", name, (long long)size);
	for (uLongf at = 0; at < zn; at += 72) {
		uLongf n = zn - at < 72 ? zn - at : 72;
		const unsigned char *in = z + at;
		int o = 0;
		for (uLongf i = 0; i < n; i += 3) {
			unsigned v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
			out[o++] = b64[v >> 18 & 63];
			out[o++] = b64[v >> 12 & 63];
			out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
			out[o++] = i + 2 < n ? b64[v & 63] : '=';
		}
		out[o] = 0;
		printf("mc: d %s\n", out);
	}
	printf("mc: e %s\n", name);
	free(raw);
	free(z);
	stages++;
	stageBytes += size;
}

static void walk(const char *dir, int depth, int contents)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	if (d == NULL || depth > 12) {
		if (d) closedir(d);
		return;
	}
	while ((e = readdir(d)) != NULL) {
		char p[1024];
		struct stat st;
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
			continue;
		}
		snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
		if (lstat(p, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			walk(p, depth + 1, contents);
		} else if (S_ISREG(st.st_mode) && strcasestr(p, "metal") != NULL) {
			size_t n = strlen(e->d_name);
			if (!contents) {
				if (files < 400) printf("mc: f %lld %s\n", (long long)st.st_size, p);
				files++;
				total += st.st_size;
			} else if (n > 6 && strcmp(e->d_name + n - 6, ".stage") == 0) {
				dump(p, e->d_name, st.st_size);
			}
		}
	}
	closedir(d);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1) {
		sleep((unsigned)atoi(argv[1]));
	}
	printf("mc: begin\n");
	walk("/private/var", 0, 1);
	walk("/private/var", 0, 0);
	printf("mc: listed %llu files, %llu bytes\n", files, total);
	printf("mc: done %llu stages, %llu bytes\n", stages, stageBytes);
	return 0;
}
