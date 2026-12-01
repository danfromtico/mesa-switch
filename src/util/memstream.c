/*
 * Copyright 2020 Lag Free Games, LLC
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL VMWARE AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include "memstream.h"

#include <stdlib.h>
#include <errno.h>

#ifdef _WIN32
#include <windows.h>
#endif

bool
u_memstream_open(struct u_memstream *mem, char **bufp, size_t *sizep)
{
#ifdef _WIN32
   *mem = (struct u_memstream){0};
   *bufp = NULL;
   *sizep = 0;
   mem->bufp = bufp;
   mem->sizep = sizep;
#endif
#ifdef _GAMING_XBOX
   int err = tmpfile_s(&mem->f);
   mem->bufp = bufp;
   mem->sizep = sizep;

   return err == 0;
#elif defined(_WIN32)
   bool success = false;

   char path[MAX_PATH];
   DWORD dwResult = GetTempPath(MAX_PATH, path);
   if ((dwResult > 0) && (dwResult < MAX_PATH)) {
      char *temp = mem->temp;
      UINT uResult = GetTempFileName(path, "MEMSTREAM", 0, temp);
      if (uResult != 0) {
         FILE *f = fopen(temp, "w+b");
         success = f != NULL;
         if (!success) {
            const int saved_errno = errno;
            const DWORD saved_error = GetLastError();
            remove(temp);
            errno = saved_errno;
            SetLastError(saved_error);
         }
         if (success)
         {
            *bufp = NULL;
            *sizep = 0;
            mem->f = f;
            mem->bufp = bufp;
            mem->sizep = sizep;
         }
      }
   }

   return success;
#else
   FILE *const f = open_memstream(bufp, sizep);
   mem->f = f;
   return f != NULL;
#endif
}

#ifdef _WIN32
static int
u_memstream_update_buffer(struct u_memstream *mem)
{
   FILE *const f = mem->f;
   if (mem->error) {
      errno = mem->error;
      return -1;
   }
   if (ferror(f) || fflush(f) != 0)
      goto fail;
   long size = ftell(f);
   if (size < 0)
      goto fail;
   if (size > 0) {
      /* reserve space for the null terminator as well */
      if (*mem->bufp == NULL || *mem->sizep < (size_t)size) {
         char *buffer = realloc(*mem->bufp, (size_t)size + 1);
         if (buffer == NULL) {
            errno = ENOMEM;
            goto fail;
         }
         *mem->bufp = buffer;
      }

      if (fseek(f, 0, SEEK_SET) != 0)
         goto fail;
      if (fread(*mem->bufp, 1, size, f) != (size_t)size) {
         if (!ferror(f))
            errno = EIO;
         goto fail;
      }
      (*mem->bufp)[size] = '\0';
      /* Restore the position, also permitting the next operation to write
       * to this update stream after our read. */
      if (fseek(f, size, SEEK_SET) != 0)
         goto fail;
   } else if (*mem->bufp) {
      (*mem->bufp)[0] = '\0';
   }
   *mem->sizep = size;
   return 0;

fail:
   mem->error = errno ? errno : EIO;
   *mem->sizep = 0;
   if (*mem->bufp)
      (*mem->bufp)[0] = '\0';
   errno = mem->error;
   return -1;
}
#endif /* _WIN32 */

int
u_memstream_close(struct u_memstream *mem)
{
   FILE *const f = mem->f;

#ifdef _WIN32
   int result = u_memstream_update_buffer(mem);
   int saved_errno = errno;
   if (fclose(f) != 0 && result == 0) {
      result = -1;
      saved_errno = errno;
   }
   /* Ordinary Windows CRT streams do not grant delete sharing. */
   if (mem->temp[0] && remove(mem->temp) != 0 && result == 0) {
      result = -1;
      saved_errno = errno;
   }
   mem->f = NULL;
   if (result != 0)
      errno = saved_errno;
   return result;
#else
   return fclose(f);
#endif
}

int
u_memstream_flush(struct u_memstream *mem)
{
#ifndef _WIN32
   return fflush(mem->f);
#else
   return u_memstream_update_buffer(mem);
#endif /* _WIN32 */
}
