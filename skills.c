/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: skills and custom command discovery and metadata.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

/* ------------------------------------------------------------------------- */
/* Skills and custom commands                                                */

static char *meta_trim(const char *s, size_t n, int unquote) {
  while(n && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n')) { s++; n--; }
  while(n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
  if(unquote && n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) { s++; n -= 2; }
  return xstrndup(s, n);
}

static char *meta_body_desc(const char *body, size_t blen, int strip_hash) {
  const char *p = body, *end = body + blen;
  while(p < end) {
    const char *ln = memchr(p, '\n', (size_t)(end - p));
    size_t ll = ln ? (size_t)(ln - p) : (size_t)(end - p);
    while(ll && (p[ll - 1] == '\r' || p[ll - 1] == ' ' || p[ll - 1] == '\t')) ll--;
    size_t st = 0;
    while(st < ll && isspace((unsigned char)p[st])) st++;
    if(strip_hash && st < ll && p[st] == '#') {
      st++;
      while(st < ll && isspace((unsigned char)p[st])) st++;
    }
    if(ll > st) {
      size_t take = ll - st;
      if(take > 200) take = 200;
      return xstrndup(p + st, take);
    }
    if(!ln) break;
    p = ln + 1;
  }
  return 0;
}

typedef struct {
  char *name;
  char *desc;
  const char *body;
  size_t blen;
} META;

static void parse_meta(const char *data, size_t len, int for_skill, META *m) {
  memset(m, 0, sizeof *m);
  m->body = data;
  m->blen = len;
  if(len >= 3 && !strncmp(data, "---", 3) && (len == 3 || data[3] == '\n' || data[3] == '\r')) {
    const char *nl = memchr(data, '\n', len);
    if(nl) {
      const char *p = nl + 1, *end = data + len;
      while(p < end) {
        const char *ln = memchr(p, '\n', (size_t)(end - p));
        size_t ll = ln ? (size_t)(ln - p) : (size_t)(end - p);
        size_t l2 = ll;
        if(l2 && p[l2 - 1] == '\r') l2--;
        if(l2 == 3 && !strncmp(p, "---", 3)) {
          m->body = ln ? ln + 1 : end;
          m->blen = (size_t)(end - m->body);
          break;
        }
        if(for_skill && ll >= 5 && !strncmp(p, "name:", 5)) {
          free(m->name);
          m->name = meta_trim(p + 5, l2 > 5 ? l2 - 5 : 0, 1);
        } else if(ll >= 12 && !strncmp(p, "description:", 12)) {
          free(m->desc);
          m->desc = meta_trim(p + 12, l2 > 12 ? l2 - 12 : 0, for_skill);
        }
        if(!ln) break;
        p = ln + 1;
      }
    }
  }
  if(!m->desc || (for_skill && !*m->desc)) {
    free(m->desc);
    m->desc = meta_body_desc(m->body, m->blen, for_skill);
  }
  if(!m->desc) m->desc = xstrdup("");
}

static int command_name_reserved(const char *name) {
  static const char *const names[] = {
    "help", "quit", "clear", "new", "resume", "fork", "export", "usage",
    "skills", "mcp", "plugins", "refresh", "compact", "context", "config",
    "models", "model", "reasoning", "reasoning_effort", "verbose", "stream",
    "temperature", "name", "api_key", "endpoint", 0
  };
  for(int i = 0; names[i]; i++)
    if(!strcmp(names[i], name)) return 1;
  return 0;
}

static void load_command_file(const char *path, const char *name) {
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data) return;
  if(!len) { free(data); return; }
  META m;
  parse_meta(data, len, 0, &m);
  size_t blen = m.blen > 65536 ? 65536 : m.blen;
  char *bodydup = xstrndup(m.body, blen);
  for(int i = 0; i < NUCMD; i++) {
    if(!strcmp(UCMDS[i].name, name)) {
      free(UCMDS[i].desc);
      free(UCMDS[i].body);
      UCMDS[i].desc = m.desc;
      UCMDS[i].body = bodydup;
      free(data);
      return;
    }
  }
  if(NUCMD == CUCMD) {
    CUCMD = CUCMD ? CUCMD * 2 : 8;
    UCMDS = xrealloc(UCMDS, (size_t)CUCMD * sizeof *UCMDS);
    SOLOUA_CUR->ucmds = UCMDS;
  }
  UCMDS[NUCMD].name = xstrdup(name);
  UCMDS[NUCMD].desc = m.desc;
  UCMDS[NUCMD].body = bodydup;
  SOLOUA_CUR->nucmd = NUCMD + 1;
  free(data);
}

static void load_commands_from_dir(const char *dir) {
  if(!dir || !*dir) return;
  DIR *d = opendir(dir);
  if(!d) return;
  struct dirent *e;
  while((e = readdir(d))) {
    size_t n = strlen(e->d_name);
    if(n < 4 || strcmp(e->d_name + n - 3, ".md")) continue;
    char *name = xstrndup(e->d_name, n - 3);
    if(!*name || strlen(name) > 63) { free(name); continue; }
    int ok = 1;
    for(char *q = name; *q; q++)
      if(!isalnum((unsigned char)*q) && *q != '_' && *q != '-') { ok = 0; break; }
    if(!ok || command_name_reserved(name)) { free(name); continue; }
    char *path = path_join(dir, e->d_name);
    struct stat st;
    if(!stat(path, &st) && S_ISREG(st.st_mode)) load_command_file(path, name);
    free(path);
    free(name);
  }
  closedir(d);
}

typedef void (*DIR_LOADER)(const char *dir);

static void load_from_subdir(const char *base, const char *sub, DIR_LOADER fn) {
  if(!base || !*base) return;
  char *d = path_join(base, sub);
  fn(d);
  free(d);
}

static int ucmd_cmp(const void *a, const void *b) {
  return strcmp(((const UCMD *)a)->name, ((const UCMD *)b)->name);
}

void load_user_commands(void) {
  char *cdir = config_dir();
  if(cdir) {
    load_from_subdir(cdir, "commands", load_commands_from_dir);
    free(cdir);
  }
  const char *cwd = SOLOUA_CUR->workspace;
  if(cwd && *cwd) {
    char *root = find_git_root(cwd);
    if(root && strcmp(root, cwd))
      load_from_subdir(root, ".soloua/commands", load_commands_from_dir);
    free(root);
    load_from_subdir(cwd, ".soloua/commands", load_commands_from_dir);
  }
  if(SOLOUA_CUR->nucmd > 1) qsort(UCMDS, (size_t)SOLOUA_CUR->nucmd, sizeof *UCMDS, ucmd_cmp);
}

UCMD *find_user_command_n(const char *name, size_t n) {
  for(int i = 0; i < NUCMD; i++)
    if(strlen(UCMDS[i].name) == n && !strncmp(UCMDS[i].name, name, n)) return &UCMDS[i];
  return 0;
}

void free_user_commands(void) {
  for(int i = 0; i < NUCMD; i++) {
    free(UCMDS[i].name);
    free(UCMDS[i].desc);
    free(UCMDS[i].body);
  }
  free(UCMDS);
  SOLOUA_CUR->ucmds = 0;
  SOLOUA_CUR->nucmd = SOLOUA_CUR->cucmd = 0;
}

static int skill_cmp(const void *a, const void *b) {
  return strcmp(((const SKILL *)a)->name, ((const SKILL *)b)->name);
}

static void load_skill_file(const char *path, const char *dir_name) {
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data || !len) { free(data); return; }
  META m;
  parse_meta(data, len, 1, &m);
  char *name = m.name;
  if(!name || !*name) { free(name); name = xstrdup(dir_name); }
  char *desc = m.desc;
  // Replace an existing skill with the same name (project overrides user).
  int found = -1;
  for(int i = 0; i < NSKILL; i++) if(!strcmp(SKILLS[i].name, name)) { found = i; break; }
  if(found < 0) {
    if(NSKILL == CSKILL) {
      CSKILL = CSKILL ? CSKILL * 2 : 8;
      SKILLS = xrealloc(SKILLS, (size_t)CSKILL * sizeof *SKILLS);
      SOLOUA_CUR->skills = SKILLS;
      SOLOUA_CUR->cskill = CSKILL;
    }
    found = NSKILL;
    SOLOUA_CUR->nskill = NSKILL + 1;
    SKILLS[found].name = 0;
    SKILLS[found].desc = 0;
    SKILLS[found].path = 0;
  } else {
    free(SKILLS[found].name);
    free(SKILLS[found].desc);
    free(SKILLS[found].path);
  }
  SKILLS[found].name = name;
  SKILLS[found].desc = desc;
  SKILLS[found].path = xstrdup(path);
  free(data);
}

static void load_skills_from_dir(const char *dir) {
  if(!dir || !*dir) return;
  DIR *d = opendir(dir);
  if(!d) return;
  struct dirent *e;
  while((e = readdir(d))) {
    if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char *sub = path_join(dir, e->d_name);
    if(path_is_dir(sub)) {
      char *sp = path_join(sub, "SKILL.md");
      if(path_exists(sp)) load_skill_file(sp, e->d_name);
      free(sp);
    }
    free(sub);
  }
  closedir(d);
}

void load_skills(void) {
  char *cdir = config_dir();
  if(cdir) {
    load_from_subdir(cdir, "skills", load_skills_from_dir);
    free(cdir);
  }
  const char *cwd = SOLOUA_CUR->workspace;
  if(cwd && *cwd) {
    char *root = find_git_root(cwd);
    if(root && strcmp(root, cwd)) {
      load_from_subdir(root, ".agents/skills", load_skills_from_dir);
      load_from_subdir(root, ".soloua/skills", load_skills_from_dir);
    }
    free(root);
    load_from_subdir(cwd, ".agents/skills", load_skills_from_dir);
    load_from_subdir(cwd, ".soloua/skills", load_skills_from_dir);
  }
  if(NSKILL > 1) qsort(SKILLS, (size_t)NSKILL, sizeof *SKILLS, skill_cmp);
}

SKILL *find_skill_n(const char *name, size_t n) {
  for(int i = 0; i < NSKILL; i++)
    if(strlen(SKILLS[i].name) == n && !strncmp(SKILLS[i].name, name, n)) return &SKILLS[i];
  return 0;
}

void free_skills(void) {
  for(int i = 0; i < NSKILL; i++) {
    free(SKILLS[i].name);
    free(SKILLS[i].desc);
    free(SKILLS[i].path);
  }
  free(SKILLS);
  SOLOUA_CUR->skills = 0;
  SOLOUA_CUR->nskill = SOLOUA_CUR->cskill = 0;
}
