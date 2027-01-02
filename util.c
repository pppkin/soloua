/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "soloua.h"
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <dirent.h>
#include <ctype.h>
#include <strings.h>
#include <math.h>

int is_json_number(json_object *v) {
  if(!v) return 0;
  enum json_type t = json_object_get_type(v);
  return t == json_type_int || t == json_type_double;
}

char *xstrndup(const char *s, size_t n) {
  if(!s) return 0;
  char *p = malloc(n + 1);
  if(!p) { fputs("soloua: out of memory\n", stderr); exit(1); }
  memcpy(p, s, n);
  p[n] = 0;
  return p;
}
void close_extra_fds(int keep1, int keep2) {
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
int write_all(int fd, const char *p, size_t n) {
  while(n) {
    ssize_t w = write(fd, p, n);
    if(w > 0) { p += w; n -= (size_t)w; }
    else if(w < 0 && errno == EINTR) continue;
    else return -1;
  }
  return 0;
}

int env_name_sensitive(const char *entry) {
  const char *eq = strchr(entry, '=');
  size_t n = eq ? (size_t)(eq - entry) : strlen(entry);
  static const char *const pats[] = { "KEY", "SECRET", "TOKEN", "PASSWORD", 0 };
  for(int i = 0; pats[i]; i++) {
    size_t l = strlen(pats[i]);
    for(size_t j = 0; j + l <= n; j++)
      if(!strncasecmp(entry + j, pats[i], l)) return 1;
  }
  return 0;
}

void normalize_name(const char *s, char *out, size_t n) {
  size_t j = 0;
  for(; *s && j + 1 < n; s++) {
    if(isalnum((unsigned char)*s)) out[j++] = (char)tolower((unsigned char)*s);
  }
  out[j] = 0;
}

void read_fd_until(int fd, BUF *b, double deadline, size_t max_bytes, int *status) {
  char buf[65536];
  *status = READ_OK;
  for(;;) {
    if(IN) { *status = READ_INTERRUPTED; return; }
    if(deadline > 0 && now_mono() >= deadline) { *status = READ_TIMEOUT; return; }
    fd_set fs; FD_ZERO(&fs); FD_SET(fd, &fs);
    struct timeval tv = { 0, 100000 };
    int r = select(fd + 1, &fs, 0, 0, &tv);
    if(r > 0 && FD_ISSET(fd, &fs)) {
      ssize_t n = read(fd, buf, sizeof buf);
      if(n <= 0) return;
      if(max_bytes && b->n + (size_t)n > max_bytes) {
        *status = READ_TOO_LARGE;
        return;
      }
      ba(b, buf, (size_t)n);
    } else if(r < 0 && errno != EINTR) return;
  }
}

/* ------------------------------------------------------------------------- */
/* Line-based JSON IPC for forked workers                                    */

#define IPC_JSON (JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE)

int ipc_send_json(int fd, json_object *o) {
  const char *s = json_object_to_json_string_ext(o, IPC_JSON);
  if(!s) return -1;
  if(write_all(fd, s, strlen(s)) != 0) return -1;
  return write_all(fd, "\n", 1);
}

int ipc_extract_line(BUF *acc, char **line) {
  if(acc->n == 0) return 0;
  char *nl = memchr(acc->p, '\n', acc->n);
  if(!nl) return 0;
  size_t len = (size_t)(nl - acc->p);
  if(len > 0 && acc->p[len - 1] == '\r') len--;
  *line = xstrndup(acc->p, len);
  size_t consumed = (size_t)(nl - acc->p) + 1;
  size_t rest = acc->n - consumed;
  if(rest) memmove(acc->p, nl + 1, rest);
  acc->n = rest;
  if(acc->p) acc->p[acc->n] = 0;
  return 1;
}

int ipc_read_line(int fd, BUF *acc, char **line, double deadline,
                  volatile sig_atomic_t *cancel, int *status) {
  *line = 0;
  *status = IPC_LINE;
  if(ipc_extract_line(acc, line)) return 0;
  char tmp[65536];
  for(;;) {
    if(cancel && *cancel) { *status = IPC_INTERRUPTED; return -1; }
    double wait = 0.1;
    int timed = 0;
    if(deadline > 0) {
      timed = 1;
      double rem = deadline - now_mono();
      if(rem <= 0) { *status = IPC_TIMEOUT; return -1; }
      if(rem < wait) wait = rem;
    }
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv;
    tv.tv_sec = (time_t)wait;
    tv.tv_usec = (suseconds_t)((wait - (double)tv.tv_sec) * 1000000.0);
    if(tv.tv_usec < 0) tv.tv_usec = 0;
    int sr = select(fd + 1, &rfds, 0, 0, (timed || cancel) ? &tv : 0);
    if(sr < 0) {
      if(errno == EINTR) continue;
      *status = IPC_ERROR;
      return -1;
    }
    if(sr == 0) continue;
    ssize_t n = read(fd, tmp, sizeof tmp);
    if(n < 0) {
      if(errno == EINTR) continue;
      *status = IPC_ERROR;
      return -1;
    }
    if(n == 0) {
      if(ipc_extract_line(acc, line)) return 0;
      *status = IPC_EOF;
      return -1;
    }
    ba(acc, tmp, (size_t)n);
    if(ipc_extract_line(acc, line)) return 0;
  }
}

static char *CFG_EXPLICIT_ARG = 0;

void config_dir_set_explicit(const char *path) {
  free(CFG_EXPLICIT_ARG);
  CFG_EXPLICIT_ARG = path && *path ? xstrdup(path) : 0;
}

char *config_dir(void) {
  if(CFG_EXPLICIT_ARG && *CFG_EXPLICIT_ARG) return path_dirname(CFG_EXPLICIT_ARG);
  const char *cfg = getenv("SOLOUA_CONFIG");
  if(cfg && *cfg) return path_dirname(cfg);
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  if(xdg && *xdg) return path_join(xdg, "soloua");
  if(home && *home) {
    char *base = path_join(home, ".config");
    char *d = path_join(base, "soloua");
    free(base);
    return d;
  }
  return 0;
}

char *config_path(const char *sub) {
  char *d = config_dir();
  if(!d) return 0;
  char *p = path_join(d, sub ? sub : "");
  free(d);
  return p;
}

char *find_git_root(const char *cwd) {
  char *dir = xstrdup(cwd && *cwd ? cwd : ".");
  for(;;) {
    char *g = path_join(dir, ".git");
    int found = path_exists(g);
    free(g);
    if(found) return dir;
    if(!strcmp(dir, "/") || !strcmp(dir, ".")) break;
    char *parent = path_dirname(dir);
    if(!parent || !strcmp(parent, dir)) { free(parent); break; }
    free(dir);
    dir = parent;
  }
  free(dir);
  return 0;
}

void strip_trailing_slashes(char *path) {
  if(!path) return;
  size_t n = strlen(path);
  while(n > 1 && path[n - 1] == '/') path[--n] = 0;
}

int mkdir_p(const char *path) {
  if(!path || !*path) return 0;
  char *p = xstrdup(path);
  size_t n = strlen(p);
  while(n > 1 && p[n - 1] == '/') p[--n] = 0;
  for(size_t i = 1; i <= n; i++) {
    if(p[i] == '/' || p[i] == 0) {
      char saved = p[i];
      p[i] = 0;
      if(*p && strcmp(p, ".") != 0) {
        if(mkdir(p, 0755) != 0 && errno != EEXIST) { free(p); return -1; }
        struct stat st;
        if(stat(p, &st) != 0 || !S_ISDIR(st.st_mode)) { free(p); errno = ENOTDIR; return -1; }
      }
      p[i] = saved;
      if(saved == 0) break;
    }
  }
  free(p);
  return 0;
}

/* A regular file larger than this is refused: the tools and config readers
   take whole files into memory, and devices like /dev/zero never end. */
#define READ_FILE_MAX ((size_t)64 * 1024 * 1024)

char *read_file_all(const char *path, size_t *len_out, int *err_out) {
  if(len_out) *len_out = 0;
  struct stat st;
  if(!path || stat(path, &st) != 0) {
    if(err_out) *err_out = errno;
    return 0;
  }
  if(!S_ISREG(st.st_mode)) {
    if(err_out) *err_out = EINVAL;
    return 0;
  }
  if(st.st_size > 0 && (size_t)st.st_size > READ_FILE_MAX) {
    if(err_out) *err_out = EFBIG;
    return 0;
  }
  FILE *f = fopen(path, "rb");
  if(!f) { if(err_out) *err_out = errno; return 0; }
  BUF b; bg(&b);
  char tmp[65536];
  for(;;) {
    size_t r = fread(tmp, 1, sizeof tmp, f);
    if(r == 0) break;
    if(b.n + r > READ_FILE_MAX) {
      fclose(f);
      bfree(&b);
      if(err_out) *err_out = EFBIG;
      return 0;
    }
    ba(&b, tmp, r);
  }
  int e = ferror(f) ? (errno ? errno : EIO) : 0;
  fclose(f);
  if(e) { bfree(&b); if(err_out) *err_out = e; if(len_out) *len_out = 0; return 0; }
  if(!b.p) { b.p = calloc(1, 1); b.c = 1; }
  if(len_out) *len_out = b.n;
  if(err_out) *err_out = 0;
  return b.p;
}

int write_file_all(const char *path, const char *data, size_t len, int mkparents) {
  if(mkparents) {
    char *d = path_dirname(path);
    if(d && *d && strcmp(d, ".") != 0) {
      if(mkdir_p(d) != 0) { int e = errno; free(d); errno = e; return -1; }
    }
    free(d);
  }
  FILE *f = fopen(path, "wb");
  if(!f) return -1;
  size_t off = 0;
  while(off < len) {
    size_t w = fwrite(data + off, 1, len - off, f);
    if(w == 0) { int e = errno ? errno : EIO; fclose(f); errno = e; return -1; }
    off += w;
  }
  if(fclose(f) != 0) return -1;
  return 0;
}

/* Writes through a temp file in the same directory and renames it into
   place, so a crash or a concurrent reader never sees a partial file.
   mode 0 keeps the process default permissions. */
int write_file_atomic(const char *path, const char *data, size_t len, int mkparents, mode_t mode) {
  if(!path) return -1;
  BUF t; bg(&t);
  bf(&t, "%s.tmp.%ld", path, (long)getpid());
  if(write_file_all(t.p, data, len, mkparents) != 0) {
    int e = errno;
    remove(t.p);
    bfree(&t);
    errno = e;
    return -1;
  }
  if(mode && chmod(t.p, mode) != 0) {
    /* Permissions failed: still publish the data, the temp is private. */
  }
  if(rename(t.p, path) != 0) {
    int e = errno;
    remove(t.p);
    bfree(&t);
    errno = e;
    return -1;
  }
  bfree(&t);
  return 0;
}

int path_exists(const char *path) {
  struct stat st;
  return path && stat(path, &st) == 0;
}
int path_is_dir(const char *path) {
  struct stat st;
  return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
char *path_join(const char *a, const char *b) {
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
char *path_dirname(const char *path) {
  if(!path) return xstrdup(".");
  char *p = xstrdup(path);
  size_t n = strlen(p);
  while(n > 1 && p[n - 1] == '/') p[--n] = 0;
  char *s = strrchr(p, '/');
  if(!s) { free(p); return xstrdup("."); }
  if(s == p) { free(p); return xstrdup("/"); }
  *s = 0;
  return p;
}
char *path_basename(const char *path) {
  if(!path) return xstrdup("");
  const char *s = strrchr(path, '/');
  return xstrdup(s ? s + 1 : path);
}

char *save_temp_file(const char *prefix, const char *ext, const void *data, size_t len, char **err_out) {
  if(err_out) *err_out = 0;
  if(!TMP || !*TMP) { if(err_out) *err_out = xstrdup("no temp directory configured"); return 0; }
  if(mkdir_p(TMP) != 0) {
    if(err_out) { BUF e; bg(&e); bf(&e, "cannot create temp directory %s: %s", TMP, strerror(errno)); *err_out = e.p; }
    return 0;
  }
  const char *pfx = prefix ? prefix : "soloua";
  const char *sx = ext ? ext : "";
  BUF p; bg(&p);
  bf(&p, "%s/%s-XXXXXX%s", TMP, pfx, sx);
  int fd = mkstemps(p.p, (int)strlen(sx));
  if(fd < 0) {
    if(err_out) { BUF e; bg(&e); bf(&e, "cannot create %s: %s", p.p, strerror(errno)); *err_out = e.p; }
    bfree(&p); return 0;
  }
  int werr = 0;
  if(write_all(fd, data, len) != 0) werr = errno ? errno : EIO;
  if(close(fd) != 0 && !werr) werr = errno;
  if(werr) {
    unlink(p.p);
    if(err_out) { BUF e; bg(&e); bf(&e, "cannot write %s: %s", p.p, strerror(werr)); *err_out = e.p; }
    bfree(&p); return 0;
  }
  return p.p;
}

char *format_size(size_t bytes, char *buf, size_t n) {
  if(bytes < 1024) snprintf(buf, n, "%zuB", bytes);
  else if(bytes < 1024 * 1024) snprintf(buf, n, "%.1fKB", (double)bytes / 1024.0);
  else snprintf(buf, n, "%.1fMB", (double)bytes / (1024.0 * 1024.0));
  return buf;
}

static int line_count(const char *s, size_t len) {
  if(len == 0) return 0;
  int n = 0;
  for(size_t i = 0; i < len; i++) if(s[i] == '\n') n++;
  if(s[len - 1] != '\n') n++;
  return n;
}

void trunc_free(TRUNC *t) { free(t->content); memset(t, 0, sizeof *t); }

void truncate_head(const char *s, size_t len, int max_lines, size_t max_bytes, TRUNC *t) {
  memset(t, 0, sizeof *t);
  t->total_bytes = len;
  t->total_lines = line_count(s, len);
  if(max_lines < 0) max_lines = 0;
  if(t->total_lines <= max_lines && len <= max_bytes) {
    t->content = xstrndup(s, len);
    t->len = len;
    t->output_lines = t->total_lines;
    t->output_bytes = len;
    return;
  }
  /* First line alone over the byte limit: do not store a huge partial line. */
  size_t first_e = 0;
  while(first_e < len && s[first_e] != '\n') first_e++;
  if(first_e > max_bytes) {
    t->content = xstrdup("");
    t->truncated = 1;
    t->by_lines = 0;
    t->first_line_exceeds = 1;
    t->first_line_bytes = first_e;
    t->output_lines = 0;
    return;
  }
  BUF out; bg(&out);
  size_t pos = 0;
  int kept = 0;
  int by_lines = 1;
  while(pos < len && kept < max_lines) {
    size_t e = pos;
    while(e < len && s[e] != '\n') e++;
    size_t ll = e - pos;
    size_t need = ll + (kept > 0 ? 1 : 0);
    if(out.n + need > max_bytes) { by_lines = 0; break; }
    if(kept > 0) ba(&out, "\n", 1);
    ba(&out, s + pos, ll);
    kept++;
    pos = (e < len ? e + 1 : len);
  }
  t->truncated = kept < t->total_lines || out.n < len;
  t->by_lines = by_lines;
  t->output_lines = kept;
  t->output_bytes = out.n;
  if(!out.p) { out.p = xstrdup(""); }
  t->content = out.p;
  t->len = out.n;
}

void truncate_tail(const char *s, size_t len, int max_lines, size_t max_bytes, TRUNC *t) {
  memset(t, 0, sizeof *t);
  t->total_bytes = len;
  t->total_lines = line_count(s, len);
  if(max_lines < 0) max_lines = 0;
  if(t->total_lines <= max_lines && len <= max_bytes) {
    t->content = xstrndup(s, len);
    t->len = len;
    t->output_lines = t->total_lines;
    t->output_bytes = len;
    t->start_line = 1;
    return;
  }
  /* Walk lines backwards collecting up to max_lines / max_bytes from the end. */
  typedef struct { size_t a, b; } LR;
  LR *keep = 0;
  size_t nkeep = 0, cap = 0;
  size_t end = len;
  if(end > 0 && s[end - 1] == '\n') end--; /* last counted line ends before final newline */
  size_t out_bytes = 0;
  int partial = 0;
  size_t partial_len = 0, partial_start = 0;
  int by_lines = 1;
  while(out_bytes < max_bytes || nkeep == 0) {
    if((int)nkeep >= max_lines || t->total_lines == 0) break;
    size_t start = end;
    while(start > 0 && s[start - 1] != '\n') start--;
    size_t ll = end - start;
    size_t need = ll + (nkeep > 0 ? 1 : 0);
    if(out_bytes + need > max_bytes) {
      by_lines = 0;
      if(nkeep == 0) {
        size_t take = max_bytes < ll ? max_bytes : ll;
        partial = 1;
        partial_len = take;
        partial_start = end - take;
        nkeep = 1;
      }
      break;
    }
    if(nkeep == cap) { cap = cap ? cap * 2 : 64; keep = xrealloc(keep, cap * sizeof *keep); }
    keep[nkeep].a = start; keep[nkeep].b = end;
    out_bytes += need;
    nkeep++;
    if(start == 0) break;
    end = start - 1; /* skip newline separating previous line */
  }
  BUF out; bg(&out);
  int start_line = 1;
  if(partial) {
    ba(&out, s + partial_start, partial_len);
    t->last_line_partial = 1;
    t->by_lines = 0;
    t->output_lines = 1;
    t->start_line = t->total_lines;
    t->output_bytes = out.n;
    t->truncated = 1;
    t->len = out.n;
    t->content = out.p ? out.p : xstrdup("");
    free(keep);
    return;
  }
  start_line = t->total_lines - (int)nkeep + 1;
  for(size_t i = nkeep; i > 0; i--) {
    if(out.n > 0) ba(&out, "\n", 1);
    ba(&out, s + keep[i - 1].a, keep[i - 1].b - keep[i - 1].a);
  }
  free(keep);
  t->truncated = nkeep < (size_t)t->total_lines || out.n < len;
  t->by_lines = by_lines;
  t->output_lines = (int)nkeep;
  t->start_line = start_line;
  t->output_bytes = out.n;
  t->content = out.p ? out.p : xstrdup("");
  t->len = out.n;
}

char *truncate_line(const char *line, size_t max_chars, int *was_truncated) {
  if(was_truncated) *was_truncated = 0;
  size_t n = strlen(line);
  if(n <= max_chars) return xstrdup(line);
  if(was_truncated) *was_truncated = 1;
  BUF b; bg(&b);
  ba(&b, line, max_chars);
  bs(&b, "... [truncated]");
  return b.p;
}
