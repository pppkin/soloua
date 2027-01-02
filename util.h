/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua shared helpers: buffers, JSON shortcuts, filesystem and truncation.
*/
#ifndef SOLOUA_UTIL_H
#define SOLOUA_UTIL_H

#if defined(__GNUC__) || defined(__clang__)
#define PRINTF_FMT(a, b) __attribute__((format(printf, a, b)))
#else
#define PRINTF_FMT(a, b)
#endif

/* Fork children that end with _exit skip the gcov atexit flush. */
#ifdef SOLOUA_COVERAGE
void __gcov_dump(void);
#define COV_DUMP() __gcov_dump()
#else
#define COV_DUMP() ((void)0)
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <json-c/json.h>

/* Compact JSON helpers. A steals v, as json_object_object_add does. */
#define A(o, k, v) json_object_object_add(o, k, v)
#define S(v) json_object_new_string(v)
#define N(v) json_object_new_int(v)
#define D(v) json_object_new_double(v)
#define B(v) json_object_new_boolean(v)
static inline json_object *G(json_object *o, const char *k) {
  json_object *v = 0;
  if(o && k && json_object_object_get_ex(o, k, &v)) return v;
  return 0;
}
static inline const char *GS(json_object *o, const char *k) {
  json_object *v = G(o, k);
  return v && json_object_get_type(v) == json_type_string ? json_object_get_string(v) : 0;
}
static inline int GN(json_object *o, const char *k, int d) {
  json_object *v = G(o, k);
  if(!v) return d;
  if(json_object_get_type(v) == json_type_int) return json_object_get_int(v);
  if(json_object_get_type(v) == json_type_double) return (int)json_object_get_double(v);
  return d;
}
static inline double GD(json_object *o, const char *k, double d) {
  json_object *v = G(o, k);
  if(!v) return d;
  if(json_object_get_type(v) == json_type_double) return json_object_get_double(v);
  if(json_object_get_type(v) == json_type_int) return (double)json_object_get_int(v);
  return d;
}
static inline int GB(json_object *o, const char *k, int d) {
  json_object *v = G(o, k);
  if(!v) return d;
  if(json_object_get_type(v) == json_type_boolean) return json_object_get_boolean(v) ? 1 : 0;
  if(json_object_get_type(v) == json_type_int) return json_object_get_int(v) != 0;
  return d;
}

/* Growable byte buffer, always NUL-terminated once bytes are appended. */
typedef struct { char *p; size_t n, c; } BUF;
static inline void *xrealloc(void *p, size_t n) {
  void *q = realloc(p, n);
  if(!q && n) { fputs("soloua: out of memory\n", stderr); exit(1); }
  return q;
}
static inline void bg(BUF *b) { b->p = 0; b->n = b->c = 0; }
static inline void ba(BUF *b, const char *s, size_t l) {
  size_t need = l + 1;
  if(!need || b->n > (size_t)-1 - need) { fputs("soloua: buffer too large\n", stderr); exit(1); }
  need += b->n;
  if(!b->p || need > b->c) {
    size_t m = b->c ? b->c * 2 : 4096;
    while(m < need) {
      if(m > (size_t)-1 / 2) { m = need; break; }
      m *= 2;
    }
    b->p = xrealloc(b->p, m);
    b->c = m;
  }
  if(l) memcpy(b->p + b->n, s, l);
  b->n += l;
  b->p[b->n] = 0;
}
static inline void bs(BUF *b, const char *s) { if(s) ba(b, s, strlen(s)); }
static inline void bf(BUF *b, const char *fmt, ...) PRINTF_FMT(2, 3);
static inline void bf(BUF *b, const char *fmt, ...) {
  char tmp[1024];
  va_list ap;
  int n;
  va_start(ap, fmt);
  n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if(n < 0) { ba(b, "", 0); return; }
  if((size_t)n < sizeof tmp) { ba(b, tmp, (size_t)n); return; }
  char *big = malloc((size_t)n + 1);
  if(!big) { fputs("soloua: out of memory\n", stderr); exit(1); }
  va_start(ap, fmt);
  vsnprintf(big, (size_t)n + 1, fmt, ap);
  va_end(ap);
  ba(b, big, (size_t)n);
  free(big);
}
static inline void bfree(BUF *b) { free(b->p); b->p = 0; b->n = b->c = 0; }

static inline double now_mono(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
static inline char *xstrdup(const char *s) {
  if(!s) return 0;
  char *p = strdup(s);
  if(!p) { fputs("soloua: out of memory\n", stderr); exit(1); }
  return p;
}
char *xstrndup(const char *s, size_t n);
/* Closes every fd >= 3 except keep1/keep2, for freshly forked children. */
static inline void close_extra_fds(int keep1, int keep2) {
  const char *preload = getenv("LD_PRELOAD");
  int vg = preload && strstr(preload, "vgpreload");
  DIR *d = opendir("/proc/self/fd");
  if(d) {
    int dfd = dirfd(d);
    struct dirent *e;
    while((e = readdir(d))) {
      char *end = 0;
      long fd = strtol(e->d_name, &end, 10);
      /* Valgrind lists its reserved descriptors in /proc/self/fd. */
      if(!end || *end || fd < 3 || fd >= (1L << 20) || fd == dfd ||
         fd == keep1 || fd == keep2 || (vg && fd >= 2048)) continue;
      close((int)fd);
    }
    closedir(d);
    return;
  }
  long max = sysconf(_SC_OPEN_MAX);
  if(max < 0 || max > 65536) max = 65536;
  for(int fd = 3; fd < max; fd++) {
    if(fd == keep1 || fd == keep2) continue;
    if(fcntl(fd, F_GETFD) != -1) close(fd);
  }
}
/* Writes everything or reports -1; inline so front ends share it. */
static inline int write_all(int fd, const char *p, size_t n) {
  while(n) {
    ssize_t w = write(fd, p, n);
    if(w > 0) { p += w; n -= (size_t)w; }
    else if(w < 0 && errno == EINTR) continue;
    else return -1;
  }
  return 0;
}
/* Flattens control characters for single-line display; NUL-terminates. */
static inline void oneline(char *dst, size_t n, const char *s, size_t max) {
  size_t i = 0;
  if(!n) return;
  if(max >= n) max = n - 1;
  for(; s && s[i] && i < max; i++) {
    unsigned char c = (unsigned char)s[i];
    dst[i] = (c < 0x20 || c == 0x7f) ? ' ' : s[i];
  }
  dst[i] = 0;
}
/* Integer field (int or double) of a JSON object; 0 when absent. */
static inline long long jll(json_object *o, const char *k) {
  json_object *v = G(o, k);
  if(!v) return 0;
  if(json_object_get_type(v) == json_type_int) return (long long)json_object_get_int64(v);
  if(json_object_get_type(v) == json_type_double) return (long long)json_object_get_double(v);
  return 0;
}
/* waitpid that retries on EINTR: a cancel signal must not lose a child. */
static inline pid_t waitpid_nointr(pid_t pid, int *status, int options) {
  for(;;) {
    pid_t w = waitpid(pid, status, options);
    if(w < 0 && errno == EINTR) continue;
    return w;
  }
}
int is_json_number(json_object *v);
/* True when an environment entry looks like a secret (KEY/SECRET/TOKEN/PASSWORD). */
int env_name_sensitive(const char *entry);
void normalize_name(const char *s, char *out, size_t n);
/* read_fd_until() outcome. EOF and I/O errors both finish with READ_OK.
   max_bytes caps the output (0 = unlimited); past it the status is
   READ_TOO_LARGE and reading stops. */
enum { READ_OK = 0, READ_INTERRUPTED, READ_TIMEOUT, READ_TOO_LARGE };
void read_fd_until(int fd, BUF *b, double deadline, size_t max_bytes, int *status);

/* Line-based JSON IPC over a pipe for forked workers (codemode, subagent). */
int ipc_extract_line(BUF *acc, char **line);
int ipc_send_json(int fd, json_object *o);
enum { IPC_LINE = 0, IPC_EOF, IPC_TIMEOUT, IPC_INTERRUPTED, IPC_ERROR };
/* Returns 0 when a line was read; otherwise -1 with *status set.
   cancel is checked for Ctrl-C / soloua_cancel (NULL skips the check). */
int ipc_read_line(int fd, BUF *acc, char **line, double deadline,
                  volatile sig_atomic_t *cancel, int *status);

/* Filesystem helpers */
int mkdir_p(const char *path);
void config_dir_set_explicit(const char *path);
char *config_dir(void);
char *config_path(const char *sub);
char *find_git_root(const char *cwd);
void strip_trailing_slashes(char *path);
char *read_file_all(const char *path, size_t *len_out, int *err_out);
int write_file_all(const char *path, const char *data, size_t len, int mkparents);
int write_file_atomic(const char *path, const char *data, size_t len, int mkparents, mode_t mode);
int path_exists(const char *path);
static inline int path_is_dir(const char *path) {
  struct stat st;
  return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
static inline char *path_join(const char *a, const char *b) {
  if(!a || !*a) return xstrdup(b ? b : "");
  if(!b || !*b) return xstrdup(a);
  if(*b == '/') return xstrdup(b);
  size_t la = strlen(a);
  int slash = a[la - 1] != '/';
  BUF x; bg(&x);
  bs(&x, a);
  if(slash) ba(&x, "/", 1);
  bs(&x, b);
  return x.p;
}
/* Regular-file slurp with the shared size cap: reads, config, sessions and
   the web assets all take whole files into memory. Devices and FIFOs are
   refused (EINVAL), oversized files fail with EFBIG. */
#define READ_FILE_MAX ((size_t)64 * 1024 * 1024)
static inline char *slurp_file(const char *path, size_t *len_out) {
  if(len_out) *len_out = 0;
  struct stat st;
  if(!path || stat(path, &st) != 0) return 0;
  if(!S_ISREG(st.st_mode)) { errno = EINVAL; return 0; }
  if(st.st_size > 0 && (size_t)st.st_size > READ_FILE_MAX) { errno = EFBIG; return 0; }
  FILE *f = fopen(path, "rb");
  if(!f) return 0;
  BUF b; bg(&b);
  char tmp[65536];
  for(;;) {
    size_t r = fread(tmp, 1, sizeof tmp, f);
    if(r == 0) break;
    if(b.n + r > READ_FILE_MAX) {
      fclose(f);
      bfree(&b);
      errno = EFBIG;
      return 0;
    }
    ba(&b, tmp, r);
  }
  int e = ferror(f) ? (errno ? errno : EIO) : 0;
  fclose(f);
  if(e) { bfree(&b); errno = e; return 0; }
  if(!b.p) { b.p = calloc(1, 1); b.c = 1; }
  if(len_out) *len_out = b.n;
  return b.p;
}
/* One glob matcher for tool lookups and the web host whitelist: '*' stays
   inside a path segment, '**' crosses '/', plus '?' and '[...]'. */
static inline int glob_match(const char *pat, const char *str, int icase) {
  while(*pat) {
    if(pat[0] == '*' && pat[1] == '*') {
      while(*pat == '*') pat++;
      if(*pat == '/') {
        pat++;
        if(glob_match(pat, str, icase)) return 1;
        for(const char *p = str; *p; p++) {
          if(*p == '/' && glob_match(pat, p + 1, icase)) return 1;
        }
        return 0;
      }
      if(!*pat) return 1;
      for(const char *p = str;; p++) {
        if(glob_match(pat, p, icase)) return 1;
        if(!*p) break;
      }
      return 0;
    } else if(pat[0] == '*') {
      pat++;
      for(const char *p = str;; p++) {
        if(glob_match(pat, p, icase)) return 1;
        if(!*p || *p == '/') break;
      }
      return 0;
    } else if(pat[0] == '?') {
      if(!*str || *str == '/') return 0;
      pat++; str++;
    } else if(pat[0] == '[') {
      if(!*str || *str == '/') return 0;
      const char *p = pat + 1;
      int neg = 0;
      if(*p == '!' || *p == '^') { neg = 1; p++; }
      int matched = 0, first = 1;
      while(*p && (*p != ']' || first)) {
        first = 0;
        unsigned char a = (unsigned char)*p++;
        if(*p == '-' && p[1] && p[1] != ']') {
          p++;
          unsigned char b = (unsigned char)*p++;
          unsigned char c = (unsigned char)*str;
          if(icase) { if(tolower(c) >= tolower(a) && tolower(c) <= tolower(b)) matched = 1; }
          else if(c >= a && c <= b) matched = 1;
        } else {
          if(icase ? tolower((unsigned char)*str) == tolower(a) : (unsigned char)*str == a) matched = 1;
        }
      }
      if(*p == ']') p++;
      if(matched == neg) return 0;
      pat = p; str++;
    } else {
      char a = *pat++, b = *str++;
      if(!b) return 0;
      if(icase ? tolower((unsigned char)a) != tolower((unsigned char)b) : a != b) return 0;
    }
  }
  return *str == 0;
}
char *path_dirname(const char *path);
char *path_basename(const char *path);
char *save_temp_file(const char *prefix, const char *ext, const void *data, size_t len, char **err_out);
char *format_size(size_t bytes, char *buf, size_t n);

/* Truncation helpers */
#define DEFAULT_MAX_LINES 2000
#define DEFAULT_MAX_BYTES (50 * 1024)
#define GREP_MAX_LINE_LENGTH 500
#define STRUCTURED_OUTPUT_MAX_BYTES (1024 * 1024)
typedef struct {
  char *content; size_t len;
  int truncated;      /* something was dropped */
  int by_lines;       /* 1 lines, 0 bytes */
  int total_lines, output_lines;
  size_t total_bytes, output_bytes;
  int first_line_exceeds;
  size_t first_line_bytes;
  int last_line_partial;
  int start_line;     /* 1-based line number of first kept line */
} TRUNC;
void truncate_head(const char *s, size_t len, int max_lines, size_t max_bytes, TRUNC *t);
void truncate_tail(const char *s, size_t len, int max_lines, size_t max_bytes, TRUNC *t);
void trunc_free(TRUNC *t);
char *truncate_line(const char *line, size_t max_chars, int *was_truncated);

#endif
