#include "soloua.h"
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <dirent.h>
#include <ctype.h>
#include <math.h>

json_object *G(json_object *o, const char *k) {
  json_object *v = 0;
  if(o && k && json_object_object_get_ex(o, k, &v)) return v;
  return 0;
}
const char *GS(json_object *o, const char *k) {
  json_object *v = G(o, k);
  return v && json_object_get_type(v) == json_type_string ? json_object_get_string(v) : 0;
}
int GN(json_object *o, const char *k, int d) {
  json_object *v = G(o, k);
  if(!v) return d;
  if(json_object_get_type(v) == json_type_int) return json_object_get_int(v);
  if(json_object_get_type(v) == json_type_double) return (int)json_object_get_double(v);
  return d;
}
double GD(json_object *o, const char *k, double d) {
  json_object *v = G(o, k);
  if(!v) return d;
  if(json_object_get_type(v) == json_type_double) return json_object_get_double(v);
  if(json_object_get_type(v) == json_type_int) return (double)json_object_get_int(v);
  return d;
}
int GB(json_object *o, const char *k, int d) {
  json_object *v = G(o, k);
  if(!v) return d;
  if(json_object_get_type(v) == json_type_boolean) return json_object_get_boolean(v) ? 1 : 0;
  if(json_object_get_type(v) == json_type_int) return json_object_get_int(v) != 0;
  return d;
}
int is_json_number(json_object *v) {
  if(!v) return 0;
  enum json_type t = json_object_get_type(v);
  return t == json_type_int || t == json_type_double;
}

void bg(BUF *b) { b->p = 0; b->n = b->c = 0; }
void ba(BUF *b, const char *s, size_t l) {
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
void bs(BUF *b, const char *s) { if(s) ba(b, s, strlen(s)); }
void bf(BUF *b, const char *fmt, ...) {
  char tmp[1024];
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if(n < 0) { ba(b, "", 0); return; }
  if((size_t)n < sizeof tmp) { ba(b, tmp, (size_t)n); return; }
  char *big = malloc((size_t)n + 1);
  if(!big) { fputs("soloua: out of memory\n", stderr); exit(1); }
  va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
  ba(b, big, (size_t)n);
  free(big);
}
void bfree(BUF *b) { free(b->p); b->p = 0; b->n = b->c = 0; }

double now_mono(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
char *xstrdup(const char *s) {
  if(!s) return 0;
  char *p = strdup(s);
  if(!p) { fputs("soloua: out of memory\n", stderr); exit(1); }
  return p;
}
char *xstrndup(const char *s, size_t n) {
  if(!s) return 0;
  char *p = malloc(n + 1);
  if(!p) { fputs("soloua: out of memory\n", stderr); exit(1); }
  memcpy(p, s, n);
  p[n] = 0;
  return p;
}
void *xrealloc(void *p, size_t n) {
  void *q = realloc(p, n);
  if(!q && n) { fputs("soloua: out of memory\n", stderr); exit(1); }
  return q;
}

void close_extra_fds(int keep1, int keep2) {
  DIR *d = opendir("/proc/self/fd");
  if(d) {
    int dfd = dirfd(d);
    struct dirent *e;
    while((e = readdir(d))) {
      char *end = 0;
      long fd = strtol(e->d_name, &end, 10);
      /* Valgrind lists synthetic 2M+ descriptors in /proc/self/fd. */
      if(!end || *end || fd < 3 || fd >= (1L << 20) || fd == dfd ||
         fd == keep1 || fd == keep2) continue;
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

void normalize_name(const char *s, char *out, size_t n) {
  size_t j = 0;
  for(; *s && j + 1 < n; s++) {
    if(isalnum((unsigned char)*s)) out[j++] = (char)tolower((unsigned char)*s);
  }
  out[j] = 0;
}

void read_fd_until(int fd, BUF *b, double deadline, int *status) {
  char buf[65536];
  *status = 0;
  for(;;) {
    if(IN) { *status = 1; return; }
    if(deadline > 0 && now_mono() >= deadline) { *status = 2; return; }
    fd_set fs; FD_ZERO(&fs); FD_SET(fd, &fs);
    struct timeval tv = { 0, 100000 };
    int r = select(fd + 1, &fs, 0, 0, &tv);
    if(r > 0 && FD_ISSET(fd, &fs)) {
      ssize_t n = read(fd, buf, sizeof buf);
      if(n <= 0) return;
      ba(b, buf, (size_t)n);
    } else if(r < 0 && errno != EINTR) return;
  }
}

char *config_dir(void) {
  if(CFG_FILE_ARG && *CFG_FILE_ARG) return path_dirname(CFG_FILE_ARG);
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

char *read_file_all(const char *path, size_t *len_out, int *err_out) {
  FILE *f = fopen(path, "rb");
  if(!f) { if(err_out) *err_out = errno; if(len_out) *len_out = 0; return 0; }
  BUF b; bg(&b);
  char tmp[65536];
  for(;;) {
    size_t r = fread(tmp, 1, sizeof tmp, f);
    if(r == 0) break;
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
