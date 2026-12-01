/* SPDX-License-Identifier: MIT
 * Real stdio and complete Windows memstream implementation. Only Win32 temp
 * naming and the named fault points are substituted on this POSIX CPU host. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include "windows.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)
static DWORD last_error;
static int failure, open_files, temp_files;
static FILE *active;
static char root[PATH_MAX];
DWORD GetLastError(void) { return last_error; }
void SetLastError(DWORD e) { last_error = e; }
DWORD GetTempPath(DWORD n, char *out) {
   if (failure == 1) { last_error = ERROR_ACCESS_DENIED; return 0; }
   CHECK(strlen(root) + 1 < n); strcpy(out, root); return strlen(out);
}
UINT GetTempFileName(const char *path, const char *prefix, UINT unique, char *out) {
   snprintf(out, MAX_PATH, "%s/mem-XXXXXX", path);
   int fd = mkstemp(out); CHECK(fd >= 0); close(fd); ++temp_files; return 1;
}
static FILE *controlled_fopen(const char *name, const char *mode) {
   if (failure == 2) { errno = EACCES; last_error = ERROR_ACCESS_DENIED; return NULL; }
   active = fopen(name, mode); CHECK(active); ++open_files; return active;
}
static int controlled_fclose(FILE *f) {
   CHECK(f == active && open_files == 1); active = NULL; --open_files;
   return fclose(f);
}
static int controlled_remove(const char *name) {
   /* Model ordinary Windows fopen: deletion while still open is denied. */
   if (active) { errno = EACCES; return -1; }
   int r = remove(name); if (!r) --temp_files; return r;
}
static void *controlled_realloc(void *p, size_t n) {
   if (failure == 3) { errno = ENOMEM; return NULL; }
   return realloc(p, n);
}
static long controlled_ftell(FILE *f) {
   if (failure == 4) { errno = EIO; return -1; } return ftell(f);
}
static int controlled_fseek(FILE *f, long n, int whence) {
   if (failure == 5) { errno = EIO; return -1; } return fseek(f, n, whence);
}
static size_t controlled_fread(void *p, size_t s, size_t n, FILE *f) {
   return fread(p, s, failure == 6 && n ? n - 1 : n, f);
}
static int controlled_fflush(FILE *f) {
   if (failure == 7) { errno = ENOSPC; return -1; } return fflush(f);
}
#define _WIN32 1
#define fopen controlled_fopen
#define fclose controlled_fclose
#define remove controlled_remove
#define realloc controlled_realloc
#define ftell controlled_ftell
#define fseek controlled_fseek
#define fread controlled_fread
#define fflush controlled_fflush
#include "@ROOT@/src/util/memstream.c"
#undef _WIN32
#undef fopen
#undef fclose
#undef remove
#undef realloc
#undef ftell
#undef fseek
#undef fread
#undef fflush

int main(void) {
   strcpy(root, "/tmp/nvk-memstream-XXXXXX"); CHECK(mkdtemp(root));
   for (int f = 1; f <= 2; ++f) {
      struct u_memstream m; char *data = NULL; size_t size = 0;
      failure = f; CHECK(!u_memstream_open(&m, &data, &size));
      CHECK(!open_files && !temp_files && !data && !size);
      CHECK(GetLastError() == ERROR_ACCESS_DENIED);
   }
   for (int f = 0; f <= 7; ++f) {
      if (f == 1 || f == 2) continue;
      struct u_memstream m; char *data = NULL; size_t size = 0;
      failure = 0; CHECK(u_memstream_open(&m, &data, &size));
      CHECK(u_memstream_flush(&m) == 0 && size == 0);
      CHECK(fputs("old", m.f) >= 0 && u_memstream_flush(&m) == 0);
      char *old = data;
      CHECK(size == 3 && !strcmp(data, "old"));
      CHECK(fputs("-new", m.f) >= 0);
      failure = f;
      int result = u_memstream_flush(&m);
      if (f) {
         CHECK(result == -1 && size == 0);
         if (f == 3) CHECK(errno == ENOMEM && data == old);
         failure = 0; CHECK(u_memstream_flush(&m) == -1);
         CHECK(u_memstream_close(&m) == -1);
      } else {
         CHECK(!result && size == 7 && !strcmp(data, "old-new"));
         CHECK(!u_memstream_flush(&m) && size == 7);
         CHECK(!u_memstream_close(&m));
      }
      CHECK(!open_files && !temp_files); free(data);
   }
   CHECK(!rmdir(root));
   puts("PASS memstream: normal/empty/repeated flush, append, 7 faults, sticky errors and exact cleanup");
}
