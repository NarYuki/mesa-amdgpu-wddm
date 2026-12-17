/*
 * Copyright © 2014 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */


#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>

#include "util/compress.h"
#include "util/crc32.h"
#include "util/u_debug.h"
#include "util/disk_cache.h"
#include "util/disk_cache_os.h"

#if DETECT_OS_WINDOWS

#include <windows.h>

bool
disk_cache_get_function_identifier(void *ptr, blake3_hasher *ctx)
{
   HMODULE mod = NULL;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      (LPCWSTR)ptr,
                      &mod);
   if (!mod)
      return false;

   WCHAR filename[MAX_PATH];
   DWORD filename_length = GetModuleFileNameW(mod, filename, ARRAY_SIZE(filename));

   if (filename_length == 0 || filename_length == ARRAY_SIZE(filename))
      return false;

   HANDLE mod_as_file = CreateFileW(
        filename,
        GENERIC_READ,
        FILE_SHARE_READ,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
   if (mod_as_file == INVALID_HANDLE_VALUE)
      return false;

   FILETIME time;
   bool ret = GetFileTime(mod_as_file, NULL, NULL, &time);
   if (ret)
      _mesa_blake3_update(ctx, &time, sizeof(time));
   CloseHandle(mod_as_file);
   return ret;
}

#endif

#ifdef ENABLE_SHADER_CACHE

#include <stdio.h>

#include "util/blob.h"
#include "util/macros.h"
#include "util/os_misc.h"
#include "util/ralloc.h"
#include "util/rand_xor.h"
#include "util/u_atomic.h"

/* The format of a cache entry and the entry points of the single-file and
 * database caches do not depend on the operating system. What does (the
 * cache directory, reading, writing and evicting the files of the multi-file
 * cache and mapping its index) follows below, once for Windows and once for
 * the other systems.
 */

static void *
parse_and_validate_cache_item(struct disk_cache *cache, void *cache_item,
                              size_t cache_item_size, size_t *size)
{
   uint8_t *uncompressed_data = NULL;

   struct blob_reader ci_blob_reader;
   blob_reader_init(&ci_blob_reader, cache_item, cache_item_size);

   size_t header_size = cache->driver_keys_blob_size;
   const void *keys_blob = blob_read_bytes(&ci_blob_reader, header_size);
   if (ci_blob_reader.overrun)
      goto fail;

   /* Check for extremely unlikely hash collisions */
   if (memcmp(cache->driver_keys_blob, keys_blob, header_size) != 0) {
      assert(!"Mesa cache keys mismatch!");
      goto fail;
   }

   uint32_t md_type = blob_read_uint32(&ci_blob_reader);
   if (ci_blob_reader.overrun)
      goto fail;

   if (md_type == CACHE_ITEM_TYPE_GLSL) {
      uint32_t num_keys = blob_read_uint32(&ci_blob_reader);
      if (ci_blob_reader.overrun)
         goto fail;

      /* The cache item metadata is currently just used for distributing
       * precompiled shaders, they are not used by Mesa so just skip them for
       * now.
       * TODO: pass the metadata back to the caller and do some basic
       * validation.
       */
      blob_skip_bytes(&ci_blob_reader, num_keys * sizeof(cache_key));
      if (ci_blob_reader.overrun)
         goto fail;
   }

   /* Load the CRC that was created when the file was written. */
   struct cache_entry_file_data *cf_data =
      (struct cache_entry_file_data *)
         blob_read_bytes(&ci_blob_reader, sizeof(struct cache_entry_file_data));
   if (ci_blob_reader.overrun)
      goto fail;

   size_t cache_data_size = ci_blob_reader.end - ci_blob_reader.current;
   const uint8_t *data = (uint8_t *) blob_read_bytes(&ci_blob_reader, cache_data_size);

   /* Check the data for corruption */
   if (cf_data->crc32 != util_hash_crc32(data, cache_data_size))
      goto fail;

   /* Uncompress the cache data */
   uncompressed_data = malloc(cf_data->uncompressed_size);
   if (!uncompressed_data)
      goto fail;

   if (cache->compression_disabled) {
      if (cf_data->uncompressed_size != cache_data_size)
         goto fail;

      memcpy(uncompressed_data, data, cache_data_size);
   } else {
      if (!util_compress_inflate(data, cache_data_size, uncompressed_data,
                                 cf_data->uncompressed_size))
         goto fail;
   }

   if (size)
      *size = cf_data->uncompressed_size;

   return uncompressed_data;

 fail:
   free(uncompressed_data);

   return NULL;
}

/* Return a filename within the cache's directory corresponding to 'key'.
 *
 * Returns NULL if out of memory.
 */
char *
disk_cache_get_cache_filename(struct disk_cache *cache, const cache_key key)
{
   char buf[BLAKE3_HEX_LEN];
   char *filename;

   if (cache->path_init_failed)
      return NULL;

   _mesa_blake3_format(buf, key);

   /* "<path>/<2 hex digits>/<the other hex digits>" */
   size_t size = strlen(cache->path) + 1 + 2 + 1 + strlen(buf + 2) + 1;
   filename = malloc(size);
   if (!filename)
      return NULL;

   snprintf(filename, size, "%s/%c%c/%s", cache->path, buf[0],
            buf[1], buf + 2);

   return filename;
}

static bool
create_cache_item_header_and_blob(struct disk_cache_put_job *dc_job,
                                  struct blob *cache_blob)
{

   /* Compress the cache item data */
   size_t max_buf = util_compress_max_compressed_len(dc_job->size);
   size_t compressed_size;
   void *compressed_data;

   if (dc_job->cache->compression_disabled) {
      compressed_size = dc_job->size;
      compressed_data = dc_job->data;
   } else {
      compressed_data = malloc(max_buf);
      if (compressed_data == NULL)
         return false;
      compressed_size =
         util_compress_deflate(dc_job->data, dc_job->size,
                              compressed_data, max_buf);
      if (compressed_size == 0)
         goto fail;
   }

   /* Copy the driver_keys_blob, this can be used find information about the
    * mesa version that produced the entry or deal with hash collisions,
    * should that ever become a real problem.
    */
   if (!blob_write_bytes(cache_blob, dc_job->cache->driver_keys_blob,
                         dc_job->cache->driver_keys_blob_size))
      goto fail;

   /* Write the cache item metadata. This data can be used to deal with
    * hash collisions, as well as providing useful information to 3rd party
    * tools reading the cache files.
    */
   if (!blob_write_uint32(cache_blob, dc_job->cache_item_metadata.type))
      goto fail;

   if (dc_job->cache_item_metadata.type == CACHE_ITEM_TYPE_GLSL) {
      if (!blob_write_uint32(cache_blob, dc_job->cache_item_metadata.num_keys))
         goto fail;

      size_t metadata_keys_size =
         dc_job->cache_item_metadata.num_keys * sizeof(cache_key);
      if (!blob_write_bytes(cache_blob, dc_job->cache_item_metadata.keys[0],
                            metadata_keys_size))
         goto fail;
   }

   /* Create CRC of the compressed data. We will read this when restoring the
    * cache and use it to check for corruption.
    */
   struct cache_entry_file_data cf_data;
   cf_data.crc32 = util_hash_crc32(compressed_data, compressed_size);
   cf_data.uncompressed_size = dc_job->size;

   if (!blob_write_bytes(cache_blob, &cf_data, sizeof(cf_data)))
      goto fail;

   /* Finally copy the compressed cache blob */
   if (!blob_write_bytes(cache_blob, compressed_data, compressed_size))
      goto fail;

   if (!dc_job->cache->compression_disabled)
      free(compressed_data);

   return true;

 fail:
   if (!dc_job->cache->compression_disabled)
      free(compressed_data);

   return false;
}

bool
disk_cache_enabled()
{
   /* If running as a users other than the real user disable cache */
   if (!__normal_user())
      return false;

   /* At user request, disable shader cache entirely.
    * Disk cache is not enabled by default for android, for most
    * applications the EGL layer uses EGL_ANDROID_blob_cache to manage
    * the cache itself, however those that wish to use the cache directly
    * can set `mesa.shader.cache.disable=false` property.
    * Don't forget to also set the shader cache path to something readable
    * and writable by the application via `mesa.shader.cache.dir`.
    */
#if defined(SHADER_CACHE_DISABLE_BY_DEFAULT) || DETECT_OS_ANDROID
   bool disable_by_default = true;
#else
   bool disable_by_default = false;
#endif
   char *envvar_name = "MESA_SHADER_CACHE_DISABLE";
#if !DETECT_OS_ANDROID
   if (!os_get_option(envvar_name)) {
      envvar_name = "MESA_GLSL_CACHE_DISABLE";
      if (os_get_option(envvar_name))
         fprintf(stderr,
                 "*** MESA_GLSL_CACHE_DISABLE is deprecated; "
                 "use MESA_SHADER_CACHE_DISABLE instead ***\n");
   }
#endif

   if (debug_get_bool_option(envvar_name, disable_by_default) ||
       /* MESA_GLSL_DISABLE_IO_OPT must disable the cache to get expected
        * results because it only takes effect on a cache miss. */
       debug_get_bool_option("MESA_GLSL_DISABLE_IO_OPT", false))
      return false;

   return true;
}

void *
disk_cache_load_item_foz(struct disk_cache *cache, const cache_key key,
                         size_t *size)
{
   size_t cache_tem_size = 0;
   void *cache_item = foz_read_entry(&cache->foz_db, key, &cache_tem_size);
   if (!cache_item)
      return NULL;

   uint8_t *uncompressed_data =
       parse_and_validate_cache_item(cache, cache_item, cache_tem_size, size);
   free(cache_item);

   return uncompressed_data;
}

bool
disk_cache_write_item_to_disk_foz(struct disk_cache_put_job *dc_job)
{
   struct blob cache_blob;
   blob_init(&cache_blob);

   if (!create_cache_item_header_and_blob(dc_job, &cache_blob))
      return false;

   bool r = foz_write_entry(&dc_job->cache->foz_db, dc_job->key,
                            cache_blob.data, cache_blob.size);

   blob_finish(&cache_blob);
   return r;
}

bool
disk_cache_load_cache_index_foz(void *mem_ctx, struct disk_cache *cache)
{
   /* Load cache index into a hash map (from fossilise files) */
   return foz_prepare(&cache->foz_db, cache->path);
}

void *
disk_cache_db_load_item(struct disk_cache *cache, const cache_key key,
                        size_t *size)
{
   size_t cache_tem_size = 0;
   void *cache_item = mesa_cache_db_multipart_read_entry(&cache->cache_db,
                                                         key, &cache_tem_size);
   if (!cache_item)
      return NULL;

   uint8_t *uncompressed_data =
       parse_and_validate_cache_item(cache, cache_item, cache_tem_size, size);
   free(cache_item);

   return uncompressed_data;
}

bool
disk_cache_db_write_item_to_disk(struct disk_cache_put_job *dc_job)
{
   struct blob cache_blob;
   blob_init(&cache_blob);

   if (!create_cache_item_header_and_blob(dc_job, &cache_blob))
      return false;

   bool r = mesa_cache_db_multipart_entry_write(&dc_job->cache->cache_db,
                                                dc_job->key, cache_blob.data,
                                                cache_blob.size);

   blob_finish(&cache_blob);
   return r;
}

bool
disk_cache_db_load_cache_index(void *mem_ctx, struct disk_cache *cache)
{
   return mesa_cache_db_multipart_open(&cache->cache_db, cache->path);
}

#if DETECT_OS_WINDOWS

/* Windows implementation of the multi-file cache, on the Win32 API only.
 *
 * Paths are kept as UTF-8 strings (cache->path and the names made from it)
 * and converted to UTF-16 for every call, so that a cache below a user
 * profile with a non-ASCII name works.
 *
 * Only DISK_CACHE_MULTI_FILE is supported: the single-file (Fossilize) and
 * database caches get no directory here, which leaves such a cache disabled.
 */

/* What one cache file is counted as in the cache size: its length rounded up
 * to the usual NTFS cluster. The same rule is used when a file is added and
 * when it is removed.
 */
#define CACHE_FILE_SIZE_UNIT 4096

#define FILETIME_TICKS_PER_DAY (24ull * 60 * 60 * 10000000)

static uint64_t
accounted_file_size(uint64_t size)
{
   return (size + CACHE_FILE_SIZE_UNIT - 1) & ~(uint64_t)(CACHE_FILE_SIZE_UNIT - 1);
}

static uint64_t
filetime_to_u64(const FILETIME *ft)
{
   return ((uint64_t)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
}

/* Convert a UTF-8 string to a malloc'ed UTF-16 string.
 *
 * Returns NULL on any error.
 */
static WCHAR *
utf8_to_wide(const char *str)
{
   int len = MultiByteToWideChar(CP_UTF8, 0, str, -1, NULL, 0);
   if (len <= 0)
      return NULL;

   WCHAR *wstr = malloc(len * sizeof(WCHAR));
   if (wstr && MultiByteToWideChar(CP_UTF8, 0, str, -1, wstr, len) != len) {
      free(wstr);
      wstr = NULL;
   }

   return wstr;
}

/* Return "<dir>\<name>" as a malloc'ed UTF-16 string, NULL if out of memory. */
static WCHAR *
join_path_wide(const WCHAR *dir, const WCHAR *name)
{
   size_t dir_len = wcslen(dir);
   size_t name_len = wcslen(name);
   WCHAR *path = malloc((dir_len + 1 + name_len + 1) * sizeof(WCHAR));
   if (!path)
      return NULL;

   memcpy(path, dir, dir_len * sizeof(WCHAR));
   path[dir_len] = L'\\';
   memcpy(path + dir_len + 1, name, (name_len + 1) * sizeof(WCHAR));

   return path;
}

/* Read an environment variable as a UTF-8 string ralloc'ed off of 'ctx'.
 *
 * Returns NULL if the variable is not set, is empty, or on any error.
 */
static char *
get_env_utf8(void *ctx, const WCHAR *name)
{
   char *value = NULL;

   DWORD size = GetEnvironmentVariableW(name, NULL, 0);
   if (size <= 1)
      return NULL;

   WCHAR *wvalue = malloc(size * sizeof(WCHAR));
   if (!wvalue)
      return NULL;

   DWORD len = GetEnvironmentVariableW(name, wvalue, size);
   if (len == 0 || len >= size)
      goto done;

   int utf8_size = WideCharToMultiByte(CP_UTF8, 0, wvalue, -1, NULL, 0,
                                       NULL, NULL);
   if (utf8_size <= 0)
      goto done;

   value = ralloc_size(ctx, utf8_size);
   if (value && WideCharToMultiByte(CP_UTF8, 0, wvalue, -1, value, utf8_size,
                                    NULL, NULL) != utf8_size) {
      ralloc_free(value);
      value = NULL;
   }

 done:
   free(wvalue);
   return value;
}

static bool
is_directory_wide(const WCHAR *path)
{
   DWORD attributes = GetFileAttributesW(path);

   return attributes != INVALID_FILE_ATTRIBUTES &&
          (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

/* Create the directory 'path', and its parents where they are missing.
 * Another process creating the same directories at the same time is fine.
 * 'path' is modified while the function runs and restored before it returns.
 */
static bool
create_dir_with_parents(WCHAR *path)
{
   if (CreateDirectoryW(path, NULL))
      return true;

   DWORD error = GetLastError();
   if (error == ERROR_ALREADY_EXISTS)
      return is_directory_wide(path);
   if (error != ERROR_PATH_NOT_FOUND)
      return false;

   /* The parent is missing: cut the last component off and create that. */
   size_t len = wcslen(path);
   while (len > 0 && (path[len - 1] == L'\\' || path[len - 1] == L'/'))
      len--;
   while (len > 0 && path[len - 1] != L'\\' && path[len - 1] != L'/')
      len--;
   if (len <= 1)
      return false;

   WCHAR separator = path[len - 1];
   path[len - 1] = L'\0';
   bool parent_created = create_dir_with_parents(path);
   path[len - 1] = separator;
   if (!parent_created)
      return false;

   return CreateDirectoryW(path, NULL) ||
          (GetLastError() == ERROR_ALREADY_EXISTS && is_directory_wide(path));
}

/* Concatenate an existing path and a new name to form a new path.  If the new
 * path does not exist as a directory, create it (with its parents) if the
 * mkdir param is set, then return the resulting name of the new path
 * (ralloc'ed off of 'ctx').
 *
 * Returns NULL on any error, such as:
 *
 *      <path>\<name> exists but is not a directory
 *      <path>\<name> cannot be created as a directory
 *      <path>\<name> does not exist and mkdir param is false
 */
static char *
concatenate_and_mkdir(void *ctx, const char *path, const char *name,
                      bool mkdir)
{
   char *new_path = ralloc_asprintf(ctx, "%s\\%s", path, name);
   if (!new_path)
      return NULL;

   WCHAR *wpath = utf8_to_wide(new_path);
   if (!wpath)
      return NULL;

   bool found = is_directory_wide(wpath);
   if (!found && mkdir) {
      found = create_dir_with_parents(wpath);
      if (!found) {
         fprintf(stderr, "Failed to create %s for shader cache (error %lu)"
                         "---disabling.\n", new_path,
                 (unsigned long)GetLastError());
      }
   }
   free(wpath);

   return found ? new_path : NULL;
}

/* Determine path for cache based on the first defined name as follows:
 *
 *   %MESA_SHADER_CACHE_DIR%\mesa_shader_cache
 *   %LOCALAPPDATA%\mesa_shader_cache
 *
 * A custom cache directory name replaces 'mesa_shader_cache'.
 *
 * Only DISK_CACHE_MULTI_FILE has a directory on Windows; NULL is returned for
 * the other cache types, which makes their creation fail before anything is
 * written to disk.
 *
 * If the mkdir param is set we create the directory if it doesn't already
 * exist, if it does not exist and the param is false NULL will be returned.
 */
const char *
disk_cache_generate_cache_dir(void *mem_ctx, const char *gpu_name,
                              const char *driver_id,
                              const char *cache_dir_name_custom,
                              enum disk_cache_type cache_type,
                              bool mkdir)
{
   if (cache_type != DISK_CACHE_MULTI_FILE)
      return NULL;

   const char *cache_dir_name =
      cache_dir_name_custom ? cache_dir_name_custom : CACHE_DIR_NAME;

   char *path = get_env_utf8(mem_ctx, L"MESA_SHADER_CACHE_DIR");

   if (!path) {
      path = get_env_utf8(mem_ctx, L"MESA_GLSL_CACHE_DIR");
      if (path)
         fprintf(stderr,
                 "*** MESA_GLSL_CACHE_DIR is deprecated; "
                 "use MESA_SHADER_CACHE_DIR instead ***\n");
   }

   if (!path)
      path = get_env_utf8(mem_ctx, L"LOCALAPPDATA");

   if (!path)
      return NULL;

   return concatenate_and_mkdir(mem_ctx, path, cache_dir_name, mkdir);
}

/* One entry of a directory, as far as eviction needs it. The names the cache
 * makes are at most BLAKE3_HEX_LEN characters long; longer ones are not ours
 * and are left alone.
 */
struct lru_entry {
   /* The later of the last access and the last write time. */
   uint64_t time;
   /* The size the file is counted as in the cache size. */
   uint64_t size;
   WCHAR name[BLAKE3_HEX_LEN + 8];
};

static int
compare_lru_entries(const void *a, const void *b)
{
   const struct lru_entry *ea = a;
   const struct lru_entry *eb = b;

   if (ea->time != eb->time)
      return ea->time < eb->time ? -1 : 1;
   return 0;
}

/* List the entries of the directory 'dir', sorted from the least to the most
 * recently used: the sub-directories with a two-character name if
 * 'sub_directories' is set, else the regular files not having a name with a
 * trailing ".tmp".
 *
 * Returns a malloc'ed array of 'count' entries, or NULL if there is none or
 * on any error.
 */
static struct lru_entry *
list_directory_lru(const WCHAR *dir, bool sub_directories, unsigned *count)
{
   struct lru_entry *entries = NULL;
   unsigned num_entries = 0, max_entries = 0;

   *count = 0;

   WCHAR *pattern = join_path_wide(dir, L"*");
   if (!pattern)
      return NULL;

   WIN32_FIND_DATAW find_data;
   HANDLE find = FindFirstFileExW(pattern, FindExInfoBasic, &find_data,
                                  FindExSearchNameMatch, NULL,
                                  FIND_FIRST_EX_LARGE_FETCH);
   free(pattern);
   if (find == INVALID_HANDLE_VALUE)
      return NULL;

   do {
      const WCHAR *name = find_data.cFileName;
      size_t len = wcslen(name);
      bool is_dir = find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;

      if (len >= ARRAY_SIZE(entries->name))
         continue;

      if (sub_directories) {
         if (!is_dir || len != 2 || wcscmp(name, L"..") == 0)
            continue;
      } else {
         if (is_dir || (len >= 4 && wcscmp(&name[len - 4], L".tmp") == 0))
            continue;
      }

      if (num_entries == max_entries) {
         unsigned new_max = max_entries ? max_entries * 2 : 64;
         struct lru_entry *tmp = realloc(entries, new_max * sizeof(*entries));
         if (!tmp)
            break;
         entries = tmp;
         max_entries = new_max;
      }

      struct lru_entry *entry = &entries[num_entries++];
      uint64_t access_time = filetime_to_u64(&find_data.ftLastAccessTime);
      uint64_t write_time = filetime_to_u64(&find_data.ftLastWriteTime);
      entry->time = MAX2(access_time, write_time);
      entry->size =
         accounted_file_size(((uint64_t)find_data.nFileSizeHigh << 32) |
                             find_data.nFileSizeLow);
      memcpy(entry->name, name, (len + 1) * sizeof(WCHAR));
   } while (FindNextFileW(find, &find_data));

   FindClose(find);

   if (num_entries)
      qsort(entries, num_entries, sizeof(*entries), compare_lru_entries);

   *count = num_entries;
   return entries;
}

/* Delete the least recently used 10% of the cache files in the directory
 * 'dir' (at least one). Note: This should work out to only be around 0.04%
 * of total cache items.
 *
 * Returns the size of the deleted files, (or 0 on any error). A file another
 * process deleted first is not counted.
 */
static uint64_t
unlink_lru_file_from_directory(const WCHAR *dir)
{
   unsigned count;
   struct lru_entry *entries = list_directory_lru(dir, false, &count);
   if (!entries)
      return 0;

   unsigned lru_file_count = count > 10 ? count / 10 : 1;
   uint64_t total_unlinked_size = 0;

   for (unsigned i = 0; i < lru_file_count; i++) {
      WCHAR *path = join_path_wide(dir, entries[i].name);
      if (!path)
         break;
      if (DeleteFileW(path))
         total_unlinked_size += entries[i].size;
      free(path);
   }
   free(entries);

   return total_unlinked_size;
}

/* Evict least recently used cache item */
void
disk_cache_evict_lru_item(struct disk_cache *cache)
{
   static const WCHAR hex_digits[] = L"0123456789abcdef";
   uint64_t size = 0;

   WCHAR *cache_path = utf8_to_wide(cache->path);
   if (!cache_path)
      return;

   /* With a reasonably-sized, full cache, (and with keys generated
    * from a cryptographic hash), we can choose two random hex digits
    * and reasonably expect the directory to exist with a file in it.
    * Provides pseudo-LRU eviction to reduce checking all cache files.
    */
   uint64_t rand64 = rand_xorshift128plus(cache->seed_xorshift128plus);
   const WCHAR random_name[3] = {
      hex_digits[(rand64 >> 4) & 0xf], hex_digits[rand64 & 0xf], L'\0'
   };

   WCHAR *dir_path = join_path_wide(cache_path, random_name);
   if (dir_path) {
      size = unlink_lru_file_from_directory(dir_path);
      free(dir_path);
   }

   /* In the case where the random choice of directory didn't find
    * something, we go through the existing directories from the least
    * recently used one until one of them gives a file up.
    */
   if (!size) {
      unsigned count;
      struct lru_entry *dirs = list_directory_lru(cache_path, true, &count);

      for (unsigned i = 0; i < count && !size; i++) {
         dir_path = join_path_wide(cache_path, dirs[i].name);
         if (!dir_path)
            break;
         size = unlink_lru_file_from_directory(dir_path);
         free(dir_path);
      }
      free(dirs);
   }

   free(cache_path);

   if (size)
      p_atomic_add(&cache->size->value, - (uint64_t)size);
}

void
disk_cache_evict_item(struct disk_cache *cache, char *filename)
{
   WCHAR *wfilename = utf8_to_wide(filename);
   free(filename);
   if (!wfilename)
      return;

   /* The size is only taken off the cache size if it is this call that
    * deleted the file, not another process.
    */
   WIN32_FILE_ATTRIBUTE_DATA info;
   if (GetFileAttributesExW(wfilename, GetFileExInfoStandard, &info) &&
       DeleteFileW(wfilename)) {
      uint64_t size =
         accounted_file_size(((uint64_t)info.nFileSizeHigh << 32) |
                             info.nFileSizeLow);
      p_atomic_add(&cache->size->value, - (uint64_t)size);
   }

   free(wfilename);
}

static bool
read_all(HANDLE file, void *buf, size_t count)
{
   char *in = buf;

   for (size_t done = 0; done < count;) {
      DWORD chunk = (DWORD)MIN2(count - done, (size_t)1 << 30);
      DWORD read;
      if (!ReadFile(file, in + done, chunk, &read, NULL) || read == 0)
         return false;
      done += read;
   }
   return true;
}

static bool
write_all(HANDLE file, const void *buf, size_t count)
{
   const char *out = buf;

   for (size_t done = 0; done < count;) {
      DWORD chunk = (DWORD)MIN2(count - done, (size_t)1 << 30);
      DWORD written;
      if (!WriteFile(file, out + done, chunk, &written, NULL) || written == 0)
         return false;
      done += written;
   }
   return true;
}

void *
disk_cache_load_item(struct disk_cache *cache, char *filename, size_t *size)
{
   uint8_t *data = NULL;
   uint8_t *uncompressed_data = NULL;
   HANDLE file = INVALID_HANDLE_VALUE;
   const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

   WCHAR *wfilename = utf8_to_wide(filename);
   if (!wfilename)
      goto done;

   /* Every sharing mode is allowed, so that another process can replace or
    * delete the file while it is read here. The right to write attributes is
    * for the last access time below; a cache that cannot be written to is
    * opened without it.
    */
   bool can_touch = true;
   file = CreateFileW(wfilename, GENERIC_READ | FILE_WRITE_ATTRIBUTES, share,
                      NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
   if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
      can_touch = false;
      file = CreateFileW(wfilename, GENERIC_READ, share, NULL, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN, NULL);
   }
   if (file == INVALID_HANDLE_VALUE)
      goto done;

   LARGE_INTEGER file_size;
   if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart <= 0 ||
       (uint64_t)file_size.QuadPart > SIZE_MAX)
      goto done;

   data = malloc((size_t)file_size.QuadPart);
   if (data == NULL)
      goto done;

   /* Read entire file into memory */
   if (!read_all(file, data, (size_t)file_size.QuadPart))
      goto done;

   uncompressed_data =
      parse_and_validate_cache_item(cache, data, (size_t)file_size.QuadPart,
                                    size);

   /* Windows does not keep the last access time up to date on most volumes,
    * and eviction goes by it: set it here, at most once a day for a file.
    */
   if (uncompressed_data && can_touch) {
      FILETIME access_time, now;
      GetSystemTimeAsFileTime(&now);
      if (GetFileTime(file, NULL, &access_time, NULL) &&
          filetime_to_u64(&now) >
          filetime_to_u64(&access_time) + FILETIME_TICKS_PER_DAY)
         SetFileTime(file, NULL, &now, NULL);
   }

 done:
   if (file != INVALID_HANDLE_VALUE)
      CloseHandle(file);
   free(data);
   free(wfilename);
   free(filename);

   return uncompressed_data;
}

void
disk_cache_write_item_to_disk(struct disk_cache_put_job *dc_job,
                              char *filename)
{
   HANDLE file = INVALID_HANDLE_VALUE;
   WCHAR *wfilename = NULL, *wfilename_tmp = NULL;
   struct blob cache_blob;
   blob_init(&cache_blob);

   /* Write to a temporary file to allow for an atomic rename to the
    * final destination filename, (to prevent any readers from seeing
    * a partially written file).
    */
   wfilename = utf8_to_wide(filename);
   if (!wfilename)
      goto done;

   size_t len = wcslen(wfilename);
   wfilename_tmp = malloc((len + 5) * sizeof(WCHAR));
   if (!wfilename_tmp)
      goto done;
   memcpy(wfilename_tmp, wfilename, len * sizeof(WCHAR));
   memcpy(wfilename_tmp + len, L".tmp", 5 * sizeof(WCHAR));

   /* The temporary file is opened without sharing write access, and stays
    * open until it has been renamed: a second writer of the same entry, in
    * this or another process, fails to open it and leaves the entry to the
    * first one. Sharing delete access is what allows the file to be renamed
    * and deleted while it is open here. A temporary file left behind by a
    * process that died is overwritten.
    */
   const DWORD share = FILE_SHARE_READ | FILE_SHARE_DELETE;
   file = CreateFileW(wfilename_tmp, GENERIC_WRITE, share, NULL, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);

   /* Make the two-character subdirectory within the cache as needed. */
   if (file == INVALID_HANDLE_VALUE) {
      if (GetLastError() != ERROR_PATH_NOT_FOUND)
         goto done;

      size_t dir_len = len;
      while (dir_len > 0 && wfilename[dir_len - 1] != L'/' &&
             wfilename[dir_len - 1] != L'\\')
         dir_len--;
      if (dir_len <= 1)
         goto done;

      wfilename[dir_len - 1] = L'\0';
      create_dir_with_parents(wfilename);
      wfilename[dir_len - 1] = L'/';

      file = CreateFileW(wfilename_tmp, GENERIC_WRITE, share, NULL,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (file == INVALID_HANDLE_VALUE)
         goto done;
   }

   /* Now that we hold the temporary file, we can check to see if the
    * destination file already exists. If so, another process won the race
    * between when we saw that the file didn't exist and now. In this case,
    * we don't do anything more, (to ensure the size accounting of the cache
    * doesn't get off).
    */
   if (GetFileAttributesW(wfilename) != INVALID_FILE_ATTRIBUTES) {
      DeleteFileW(wfilename_tmp);
      goto done;
   }

   /* OK, we're now on the hook to write out a file that we know is
    * not in the cache, and is also not being written out to the cache
    * by some other process.
    */
   if (!create_cache_item_header_and_blob(dc_job, &cache_blob)) {
      DeleteFileW(wfilename_tmp);
      goto done;
   }

   /* Now, finally, write out the contents to the temporary file, then
    * rename them atomically to the destination filename, and also
    * perform an atomic increment of the total cache size.
    */
   if (!write_all(file, cache_blob.data, cache_blob.size) ||
       !MoveFileExW(wfilename_tmp, wfilename, MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(wfilename_tmp);
      goto done;
   }

   p_atomic_add(&dc_job->cache->size->value,
                accounted_file_size(cache_blob.size));

 done:
   /* This close lets the next writer of this entry in, (now that the final
    * file has been renamed into place and the size has been added). A
    * temporary file deleted above goes away here.
    */
   if (file != INVALID_HANDLE_VALUE)
      CloseHandle(file);
   free(wfilename_tmp);
   free(wfilename);
   blob_finish(&cache_blob);
}

/* Create the "marker" file of the cache directory if it does not exist, and
 * set its last write time to now if that is more than a day old.
 */
void
disk_cache_touch_cache_user_marker(char *path)
{
   char *marker_path = ralloc_asprintf(NULL, "%s\\marker", path);
   if (!marker_path)
      return;

   WCHAR *wmarker_path = utf8_to_wide(marker_path);
   ralloc_free(marker_path);
   if (!wmarker_path)
      return;

   HANDLE file = CreateFileW(wmarker_path,
                             FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE |
                             FILE_SHARE_DELETE,
                             NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
   free(wmarker_path);
   if (file == INVALID_HANDLE_VALUE)
      return;

   FILETIME write_time, now;
   GetSystemTimeAsFileTime(&now);
   if (GetFileTime(file, NULL, NULL, &write_time) &&
       filetime_to_u64(&now) >
       filetime_to_u64(&write_time) + FILETIME_TICKS_PER_DAY)
      SetFileTime(file, NULL, NULL, &now);

   CloseHandle(file);
}

bool
disk_cache_mmap_cache_index(void *mem_ctx, struct disk_cache *cache)
{
   HANDLE file = INVALID_HANDLE_VALUE;
   HANDLE mapping = NULL;
   WCHAR *wpath = NULL;
   bool mapped = false;

   char *path = ralloc_asprintf(mem_ctx, "%s\\index", cache->path);
   if (path == NULL)
      goto path_fail;

   wpath = utf8_to_wide(path);
   if (wpath == NULL)
      goto path_fail;

   file = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
   if (file == INVALID_HANDLE_VALUE)
      goto path_fail;

   /* A mapping object of the expected size makes a shorter (new) index file
    * grow to that size, filled with zeroes, and fails if the disk has no
    * room for it.
    */
   size_t size = sizeof(*cache->size) + CACHE_INDEX_MAX_KEYS * CACHE_KEY_SIZE;
   mapping = CreateFileMappingW(file, NULL, PAGE_READWRITE,
                                (DWORD)((uint64_t)size >> 32), (DWORD)size,
                                NULL);
   if (mapping == NULL)
      goto path_fail;

   /* The view is shared with the other processes that map the file, so that
    * they see updates that we make.
    *
    * Note: We do use atomic addition to ensure that multiple
    * processes don't scramble the cache size recorded in the
    * index. But we don't use any locking to prevent multiple
    * processes from updating the same entry simultaneously. The idea
    * is that if either result lands entirely in the index, then
    * that's equivalent to a well-ordered write followed by an
    * eviction and a write. On the other hand, if the simultaneous
    * writes result in a corrupt entry, that's not really any
    * different than both entries being evicted, (since within the
    * guarantees of the cryptographic hash, a corrupt entry is
    * unlikely to ever match a real cache key).
    */
   cache->index_mmap = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE,
                                     0, 0, size);
   if (cache->index_mmap == NULL)
      goto path_fail;
   cache->index_mmap_size = size;

   cache->size = (p_atomic_uint64_t *) cache->index_mmap;
   cache->stored_keys = cache->index_mmap + sizeof(uint64_t);
   mapped = true;

path_fail:
   /* The view keeps the mapping object and the file alive. */
   if (mapping != NULL)
      CloseHandle(mapping);
   if (file != INVALID_HANDLE_VALUE)
      CloseHandle(file);
   free(wpath);

   return mapped;
}

void
disk_cache_destroy_mmap(struct disk_cache *cache)
{
   UnmapViewOfFile(cache->index_mmap);
}

/* Deleting the multi-file cache is what the database cache does when it
 * takes over as the cache in use. There is no database cache on Windows, so
 * the multi-file cache is kept.
 */
void
disk_cache_delete_old_cache(void)
{
}

#else /* !DETECT_OS_WINDOWS */

#include <dirent.h>
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include "utime.h"


/* Check if directory exists or if mkdir_if_needed param is set create a
 * directory named 'path' if it does not already exist.
 * This is for use by find_or_create_dir(). Use that instead.
 *
 * Returns: 0 if path already exists as a directory or if created.
 *         -1 in all other cases.
 */
static int
find_or_mkdir_if_needed(const char *path, bool mkdir_if_needed)
{
   struct stat sb;

   /* If the path exists already, then our work is done if it's a
    * directory, but it's an error if it is not.
    */
   if (stat(path, &sb) == 0) {
      if (S_ISDIR(sb.st_mode)) {
         return 0;
      } else {
         fprintf(stderr, "Cannot use %s for shader cache (not a directory)"
                         "---disabling.\n", path);
         return -1;
      }
   }

   if (!mkdir_if_needed)
      return -1;

   int ret = mkdir(path, 0700);
   if (ret == 0 || (ret == -1 && errno == EEXIST))
     return 0;

   fprintf(stderr, "Failed to create %s for shader cache (%s)---disabling.\n",
           path, strerror(errno));

   return -1;
}

/* Check if directory exists or if mkdir param is set create a directory named
 * 'path' if it does not already exist, including parent directories if
 * required.
 *
 * Returns: 0 if path already exists as a directory or if created.
 *         -1 in all other cases.
 */
static int
find_or_create_dir(const char *path, bool mkdir_with_parents_if_needed)
{
   char *p;
   const char *end;

   if (path[0] == '\0')
      return -1;

   p = strdup(path);
   end = p + strlen(p) + 1; /* end points to the \0 terminator */
   for (char *q = p; q != end; q++) {
      if (*q == '/' || q == end - 1) {
         if (q == p) {
            /* Skip the first / of an absolute path. */
            continue;
         }

         *q = '\0';

         if (find_or_mkdir_if_needed(p, mkdir_with_parents_if_needed) == -1) {
            free(p);
            return -1;
         }

         *q = '/';
      }
   }
   free(p);

   return 0;
}

/* Concatenate an existing path and a new name to form a new path.  If the new
 * path does not exist as a directory, create it if the mkdir param is set
 * then return the resulting name of the new path (ralloc'ed off of 'ctx').
 *
 * Returns NULL on any error, such as:
 *
 *      <path>/<name> exists but is not a directory
 *      <path>/<name> cannot be created as a directory
 *      <path>/<name> does not exist and mkdir param is false
 */
static char *
concatenate_and_mkdir(void *ctx, const char *path, const char *name,
                      bool mkdir)
{
   char *new_path;

   new_path = ralloc_asprintf(ctx, "%s/%s", path, name);

   if (find_or_create_dir(new_path, mkdir) == 0)
      return new_path;

   return NULL;
}

struct lru_file {
   struct list_head node;
   char *lru_name;
   size_t lru_file_size;
   time_t lru_atime;
};

static void
free_lru_file_list(struct list_head *lru_file_list)
{
   struct lru_file *e, *next;
   LIST_FOR_EACH_ENTRY_SAFE(e, next, lru_file_list, node) {
      free(e->lru_name);
      free(e);
   }
   free(lru_file_list);
}

/* Given a directory path and predicate function, create a linked list of entrys
 * with the oldest access time in that directory for which the predicate
 * returns true.
 *
 * Returns: A malloc'ed linkd list for the paths of chosen files, (or
 * NULL on any error). The caller should free the linked list via
 * free_lru_file_list() when finished.
 */
static struct list_head *
choose_lru_file_matching(const char *dir_path,
                         bool (*predicate)(const char *dir_path,
                                           const struct stat *,
                                           const char *, const size_t))
{
   DIR *dir;
   struct dirent *dir_ent;

   dir = opendir(dir_path);
   if (dir == NULL)
      return NULL;

   const int dir_fd = dirfd(dir);

   /* First count the number of files in the directory */
   unsigned total_file_count = 0;
   while ((dir_ent = readdir(dir)) != NULL) {
#ifdef HAVE_DIRENT_D_TYPE
      if (dir_ent->d_type == DT_REG) { /* If the entry is a regular file */
         total_file_count++;
      }
#else
      struct stat st;

      if (fstatat(dir_fd, dir_ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
         if (S_ISREG(st.st_mode)) {
            total_file_count++;
         }
      }
#endif
   }

   /* Reset to the start of the directory */
   rewinddir(dir);

   /* Collect 10% of files in this directory for removal. Note: This should work
    * out to only be around 0.04% of total cache items.
    */
   unsigned lru_file_count = total_file_count > 10 ? total_file_count / 10 : 1;
   struct list_head *lru_file_list = malloc(sizeof(struct list_head));
   list_inithead(lru_file_list);

   unsigned processed_files = 0;
   while (1) {
      dir_ent = readdir(dir);
      if (dir_ent == NULL)
         break;

      struct stat sb;
      if (fstatat(dir_fd, dir_ent->d_name, &sb, 0) == 0) {
         struct lru_file *entry = NULL;
         if (!list_is_empty(lru_file_list))
            entry = list_first_entry(lru_file_list, struct lru_file, node);

         if (!entry|| sb.st_atime < entry->lru_atime) {
            size_t len = strlen(dir_ent->d_name);
            if (!predicate(dir_path, &sb, dir_ent->d_name, len))
               continue;

            bool new_entry = false;
            if (processed_files < lru_file_count) {
               entry = calloc(1, sizeof(struct lru_file));
               new_entry = true;
            }
            processed_files++;

            char *tmp = realloc(entry->lru_name, len + 1);
            if (tmp) {
               /* Find location to insert new lru item. We want to keep the
                * list ordering from most recently used to least recently used.
                * This allows us to just evict the head item from the list as
                * we process the directory and find older entrys.
                */
               struct list_head *list_node = lru_file_list;
               struct lru_file *e;
               LIST_FOR_EACH_ENTRY(e, lru_file_list, node) {
                  if (sb.st_atime < entry->lru_atime) {
                     list_node = &e->node;
                     break;
                  }
               }

               if (new_entry) {
                  list_addtail(&entry->node, list_node);
               } else {
                  if (list_node != lru_file_list) {
                     list_del(lru_file_list);
                     list_addtail(lru_file_list, list_node);
                  }
               }

               entry->lru_name = tmp;
               memcpy(entry->lru_name, dir_ent->d_name, len + 1);
               entry->lru_atime = sb.st_atime;
               entry->lru_file_size = sb.st_blocks * 512;
            }
         }
      }
   }

   if (list_is_empty(lru_file_list)) {
      closedir(dir);
      free(lru_file_list);
      return NULL;
   }

   /* Create the full path for the file list we found */
   struct lru_file *e;
   LIST_FOR_EACH_ENTRY(e, lru_file_list, node) {
      char *filename = e->lru_name;
      if (asprintf(&e->lru_name, "%s/%s", dir_path, filename) < 0)
         e->lru_name = NULL;

      free(filename);
   }

   closedir(dir);

   return lru_file_list;
}

/* Is entry a regular file, and not having a name with a trailing
 * ".tmp"
 */
static bool
is_regular_non_tmp_file(const char *path, const struct stat *sb,
                        const char *d_name, const size_t len)
{
   if (!S_ISREG(sb->st_mode))
      return false;

   if (len >= 4 && strcmp(&d_name[len-4], ".tmp") == 0)
      return false;

   return true;
}

/* Returns the size of the deleted file, (or 0 on any error). */
static size_t
unlink_lru_file_from_directory(const char *path)
{
   struct list_head *lru_file_list =
      choose_lru_file_matching(path, is_regular_non_tmp_file);
   if (lru_file_list == NULL)
      return 0;

   assert(!list_is_empty(lru_file_list));

   size_t total_unlinked_size = 0;
   struct lru_file *e;
   LIST_FOR_EACH_ENTRY(e, lru_file_list, node) {
      if (unlink(e->lru_name) == 0)
         total_unlinked_size += e->lru_file_size;
   }
   free_lru_file_list(lru_file_list);

   return total_unlinked_size;
}

/* Is entry a directory with a two-character name, (and not the
 * special name of ".."). We also return false if the dir is empty.
 */
static bool
is_two_character_sub_directory(const char *path, const struct stat *sb,
                               const char *d_name, const size_t len)
{
   if (!S_ISDIR(sb->st_mode))
      return false;

   if (len != 2)
      return false;

   if (strcmp(d_name, "..") == 0)
      return false;

   char *subdir;
   if (asprintf(&subdir, "%s/%s", path, d_name) == -1)
      return false;
   DIR *dir = opendir(subdir);
   free(subdir);

   if (dir == NULL)
     return false;

   unsigned subdir_entries = 0;
   struct dirent *d;
   while ((d = readdir(dir)) != NULL) {
      if(++subdir_entries > 2)
         break;
   }
   closedir(dir);

   /* If dir only contains '.' and '..' it must be empty */
   if (subdir_entries <= 2)
      return false;

   return true;
}

/* Create the directory that will be needed for the cache file for \key.
 *
 * Obviously, the implementation here must closely match
 * _get_cache_file above.
*/
static void
make_cache_file_directory(struct disk_cache *cache, const cache_key key)
{
   char *dir;
   char buf[BLAKE3_HEX_LEN];

   _mesa_blake3_format(buf, key);
   if (asprintf(&dir, "%s/%c%c", cache->path, buf[0], buf[1]) == -1)
      return;

   find_or_create_dir(dir, true);
   free(dir);
}

static ssize_t
read_all(int fd, void *buf, size_t count)
{
   char *in = buf;
   ssize_t read_ret;
   size_t done;

   for (done = 0; done < count; done += read_ret) {
      read_ret = read(fd, in + done, count - done);
      if (read_ret == -1 || read_ret == 0)
         return -1;
   }
   return done;
}

static ssize_t
write_all(int fd, const void *buf, size_t count)
{
   const char *out = buf;
   ssize_t written;
   size_t done;

   for (done = 0; done < count; done += written) {
      written = write(fd, out + done, count - done);
      if (written == -1)
         return -1;
   }
   return done;
}

/* Evict least recently used cache item */
void
disk_cache_evict_lru_item(struct disk_cache *cache)
{
   char *dir_path;

   /* With a reasonably-sized, full cache, (and with keys generated
    * from a cryptographic hash), we can choose two random hex digits
    * and reasonably expect the directory to exist with a file in it.
    * Provides pseudo-LRU eviction to reduce checking all cache files.
    */
   uint64_t rand64 = rand_xorshift128plus(cache->seed_xorshift128plus);
   if (asprintf(&dir_path, "%s/%02" PRIx64 , cache->path, rand64 & 0xff) < 0)
      return;

   size_t size = unlink_lru_file_from_directory(dir_path);

   free(dir_path);

   if (size) {
      p_atomic_add(&cache->size->value, - (uint64_t)size);
      return;
   }

   /* In the case where the random choice of directory didn't find
    * something, we choose the least recently accessed from the
    * existing directories.
    *
    * Really, the only reason this code exists is to allow the unit
    * tests to work, (which use an artificially-small cache to be able
    * to force a single cached item to be evicted).
    */
   struct list_head *lru_file_list =
      choose_lru_file_matching(cache->path, is_two_character_sub_directory);
   if (lru_file_list == NULL)
      return;

   assert(!list_is_empty(lru_file_list));

   struct lru_file *lru_file_dir =
      list_first_entry(lru_file_list, struct lru_file, node);

   size = unlink_lru_file_from_directory(lru_file_dir->lru_name);

   free_lru_file_list(lru_file_list);

   if (size)
      p_atomic_add(&cache->size->value, - (uint64_t)size);
}

void
disk_cache_evict_item(struct disk_cache *cache, char *filename)
{
   struct stat sb;
   if (stat(filename, &sb) == -1) {
      free(filename);
      return;
   }

   unlink(filename);
   free(filename);

   if (sb.st_blocks)
      p_atomic_add(&cache->size->value, - (uint64_t)sb.st_blocks * 512);
}

void *
disk_cache_load_item(struct disk_cache *cache, char *filename, size_t *size)
{
   uint8_t *data = NULL;

   int fd = open(filename, O_RDONLY | O_CLOEXEC);
   if (fd == -1)
      goto fail;

   struct stat sb;
   if (fstat(fd, &sb) == -1)
      goto fail;

   data = malloc(sb.st_size);
   if (data == NULL)
      goto fail;

   /* Read entire file into memory */
   int ret = read_all(fd, data, sb.st_size);
   if (ret == -1)
      goto fail;

    uint8_t *uncompressed_data =
       parse_and_validate_cache_item(cache, data, sb.st_size, size);
   if (!uncompressed_data)
      goto fail;

   free(data);
   free(filename);
   close(fd);

   return uncompressed_data;

 fail:
   free(data);
   free(filename);
   if (fd != -1)
      close(fd);

   return NULL;
}

void
disk_cache_write_item_to_disk(struct disk_cache_put_job *dc_job,
                              char *filename)
{
   int fd = -1, fd_final = -1;
   struct blob cache_blob;
   blob_init(&cache_blob);

   /* Write to a temporary file to allow for an atomic rename to the
    * final destination filename, (to prevent any readers from seeing
    * a partially written file).
    */
   char *filename_tmp = NULL;
   if (asprintf(&filename_tmp, "%s.tmp", filename) == -1)
      goto done;

   fd = open(filename_tmp, O_WRONLY | O_CLOEXEC | O_CREAT, 0644);

   /* Make the two-character subdirectory within the cache as needed. */
   if (fd == -1) {
      if (errno != ENOENT)
         goto done;

      make_cache_file_directory(dc_job->cache, dc_job->key);

      fd = open(filename_tmp, O_WRONLY | O_CLOEXEC | O_CREAT, 0644);
      if (fd == -1)
         goto done;
   }

   /* With the temporary file open, we take an exclusive flock on
    * it. If the flock fails, then another process still has the file
    * open with the flock held. So just let that file be responsible
    * for writing the file.
    */
#ifdef HAVE_FLOCK
   int err = flock(fd, LOCK_EX | LOCK_NB);
#else
   struct flock lock = {
      .l_start = 0,
      .l_len = 0, /* entire file */
      .l_type = F_WRLCK,
      .l_whence = SEEK_SET
   };
   int err = fcntl(fd, F_SETLK, &lock);
#endif
   if (err == -1)
      goto done;

   /* Now that we have the lock on the open temporary file, we can
    * check to see if the destination file already exists. If so,
    * another process won the race between when we saw that the file
    * didn't exist and now. In this case, we don't do anything more,
    * (to ensure the size accounting of the cache doesn't get off).
    */
   fd_final = open(filename, O_RDONLY | O_CLOEXEC);
   if (fd_final != -1) {
      unlink(filename_tmp);
      goto done;
   }

   /* OK, we're now on the hook to write out a file that we know is
    * not in the cache, and is also not being written out to the cache
    * by some other process.
    */
   if (!create_cache_item_header_and_blob(dc_job, &cache_blob)) {
      unlink(filename_tmp);
      goto done;
   }

   /* Now, finally, write out the contents to the temporary file, then
    * rename them atomically to the destination filename, and also
    * perform an atomic increment of the total cache size.
    */
   int ret = write_all(fd, cache_blob.data, cache_blob.size);
   if (ret == -1) {
      unlink(filename_tmp);
      goto done;
   }

   ret = rename(filename_tmp, filename);
   if (ret == -1) {
      unlink(filename_tmp);
      goto done;
   }

   struct stat sb;
   if (stat(filename, &sb) == -1) {
      /* Something went wrong remove the file */
      unlink(filename);
      goto done;
   }

   p_atomic_add(&dc_job->cache->size->value, sb.st_blocks * 512);

 done:
   if (fd_final != -1)
      close(fd_final);
   /* This close finally releases the flock, (now that the final file
    * has been renamed into place and the size has been added).
    */
   if (fd != -1)
      close(fd);
   free(filename_tmp);
   blob_finish(&cache_blob);
}

/* Determine path for cache based on the first defined name as follows:
 *
 *   $MESA_SHADER_CACHE_DIR/mesa_shader_cache*
 *   $XDG_CACHE_HOME/mesa_shader_cache*
 *   $HOME/.cache/mesa_shader_cache*
 *   <pwd.pw_dir>/.cache/mesa_shader_cache*
 *
 * The directory 'mesa_shader_cache*' is named depending of cache type:
 *  - For DISK_CACHE_MULTI_FILE: mesa_shader_cache
 *  - For DISK_CACHE_SINGLE_FILE: mesa_shader_cache_sf
 *  - For DISK_CACHE_DATABASE: mesa_shader_cache_db
 *
 * If the mkdir param is set we create the directory if it doesn't already
 * exist, if it does not exist and the param is false NULL will be returned.
 */
const char *
disk_cache_generate_cache_dir(void *mem_ctx, const char *gpu_name,
                              const char *driver_id,
                              const char *cache_dir_name_custom,
                              enum disk_cache_type cache_type,
                              bool mkdir)
{

   char *cache_dir_name;

   if (cache_dir_name_custom) {
      cache_dir_name = (char *)cache_dir_name_custom;
   } else {
      cache_dir_name = CACHE_DIR_NAME;
      if (cache_type == DISK_CACHE_SINGLE_FILE)
         cache_dir_name = CACHE_DIR_NAME_SF;
      else if (cache_type == DISK_CACHE_DATABASE)
         cache_dir_name = CACHE_DIR_NAME_DB;
   }

   const char *path = os_get_option_secure("MESA_SHADER_CACHE_DIR");

   if (!path) {
      path = os_get_option_secure("MESA_GLSL_CACHE_DIR");
      if (path)
         fprintf(stderr,
                 "*** MESA_GLSL_CACHE_DIR is deprecated; "
                 "use MESA_SHADER_CACHE_DIR instead ***\n");
   }

   if (path) {
      path = concatenate_and_mkdir(mem_ctx, path, cache_dir_name, mkdir);
      if (!path)
         return NULL;
   }

   if (path == NULL) {
      const char *xdg_cache_home = os_get_option_secure("XDG_CACHE_HOME");

      if (xdg_cache_home) {
         path = concatenate_and_mkdir(mem_ctx, xdg_cache_home, cache_dir_name,
                                      mkdir);
         if (!path)
            return NULL;
      }
   }

   if (!path) {
      const char *home = os_get_option("HOME");

      if (home) {
         path = concatenate_and_mkdir(mem_ctx, home, ".cache", mkdir);
         if (!path)
            return NULL;

         path = concatenate_and_mkdir(mem_ctx, path, cache_dir_name, mkdir);
         if (!path)
            return NULL;
      }
   }

   if (!path) {
      char *buf;
      size_t buf_size;
      struct passwd pwd, *result;

      buf_size = sysconf(_SC_GETPW_R_SIZE_MAX);
      if (buf_size == -1)
         buf_size = 512;

      /* Loop until buf_size is large enough to query the directory */
      while (1) {
         buf = ralloc_size(mem_ctx, buf_size);

         getpwuid_r(getuid(), &pwd, buf, buf_size, &result);
         if (result)
            break;

         if (errno == ERANGE) {
            ralloc_free(buf);
            buf = NULL;
            buf_size *= 2;
         } else {
            return NULL;
         }
      }

      path = concatenate_and_mkdir(mem_ctx, pwd.pw_dir, ".cache", mkdir);
      if (!path)
         return NULL;

      path = concatenate_and_mkdir(mem_ctx, path, cache_dir_name, mkdir);
      if (!path)
         return NULL;
   }

   if (cache_type == DISK_CACHE_SINGLE_FILE) {
      path = concatenate_and_mkdir(mem_ctx, path, driver_id, mkdir);
      if (!path)
         return NULL;

      path = concatenate_and_mkdir(mem_ctx, path, gpu_name, mkdir);
      if (!path)
         return NULL;
   }

   return path;
}


void
disk_cache_touch_cache_user_marker(char *path)
{
   char *marker_path = NULL;
   UNUSED int _unused = asprintf(&marker_path, "%s/marker", path);
   if (!marker_path)
      return;

   time_t now = time(NULL);

   struct stat attr;
   if (stat(marker_path, &attr) == -1) {
      int fd = open(marker_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
      if (fd != -1) {
         close(fd);
      }
   } else if (now - attr.st_mtime > 60 * 60 * 24 /* One day */) {
      (void)utime(marker_path, NULL);
   }
   free(marker_path);
}

bool
disk_cache_mmap_cache_index(void *mem_ctx, struct disk_cache *cache)
{
   int fd = -1;
   bool mapped = false;

   char *path = ralloc_asprintf(mem_ctx, "%s/index", cache->path);
   if (path == NULL)
      goto path_fail;

   fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
   if (fd == -1)
      goto path_fail;

   struct stat sb;
   if (fstat(fd, &sb) == -1)
      goto path_fail;

   /* Force the index file to be the expected size. */
   size_t size = sizeof(*cache->size) + CACHE_INDEX_MAX_KEYS * CACHE_KEY_SIZE;
   if (sb.st_size != size) {
#if HAVE_POSIX_FALLOCATE
      /* posix_fallocate() ensures disk space is allocated otherwise it
       * fails if there is not enough space on the disk.
       */
      int ret = posix_fallocate(fd, 0, size);
      if (ret != 0) {
         if (ret == EOPNOTSUPP) {
            if (ftruncate(fd, size) == -1)
               goto path_fail;
         } else {
            goto path_fail;
         }
      }
#else
      /* ftruncate() allocates disk space lazily. If the disk is full
       * and it is unable to allocate disk space when accessed via
       * mmap, it will crash with a SIGBUS.
       */
      if (ftruncate(fd, size) == -1)
         goto path_fail;
#endif
   }

   /* We map this shared so that other processes see updates that we
    * make.
    *
    * Note: We do use atomic addition to ensure that multiple
    * processes don't scramble the cache size recorded in the
    * index. But we don't use any locking to prevent multiple
    * processes from updating the same entry simultaneously. The idea
    * is that if either result lands entirely in the index, then
    * that's equivalent to a well-ordered write followed by an
    * eviction and a write. On the other hand, if the simultaneous
    * writes result in a corrupt entry, that's not really any
    * different than both entries being evicted, (since within the
    * guarantees of the cryptographic hash, a corrupt entry is
    * unlikely to ever match a real cache key).
    */
   cache->index_mmap = mmap(NULL, size, PROT_READ | PROT_WRITE,
                            MAP_SHARED, fd, 0);
   if (cache->index_mmap == MAP_FAILED)
      goto path_fail;
   cache->index_mmap_size = size;

   cache->size = (p_atomic_uint64_t *) cache->index_mmap;
   cache->stored_keys = cache->index_mmap + sizeof(uint64_t);
   mapped = true;

path_fail:
   if (fd != -1)
      close(fd);

   return mapped;
}

void
disk_cache_destroy_mmap(struct disk_cache *cache)
{
   munmap(cache->index_mmap, cache->index_mmap_size);
}

static void
delete_dir(const char* path)
{
   DIR *dir = opendir(path);
   if (!dir)
      return;

   struct dirent *p;
   char *entry_path = NULL;

   while ((p = readdir(dir)) != NULL) {
      if (strcmp(p->d_name, ".") == 0 || strcmp(p->d_name, "..") == 0)
         continue;

      UNUSED int _unused = asprintf(&entry_path, "%s/%s", path, p->d_name);
      if (!entry_path)
         continue;

      struct stat st;
      if (stat(entry_path, &st)) {
         free(entry_path);
         continue;
      }
      if (S_ISDIR(st.st_mode))
         delete_dir(entry_path);
      else
         unlink(entry_path);

      free(entry_path);
   }
   closedir(dir);
   rmdir(path);
}

/* Deletes old multi-file caches, to avoid having two default caches taking up disk space. */
void
disk_cache_delete_old_cache(void)
{
   void *ctx = ralloc_context(NULL);
   const char *dirname = disk_cache_generate_cache_dir(ctx, NULL, NULL, NULL,
                                                       DISK_CACHE_MULTI_FILE, false);
   if (!dirname)
      goto finish;

   /* The directory itself doesn't get updated, so use a marker timestamp */
   char *index_path = ralloc_asprintf(ctx, "%s/marker", dirname);

   struct stat attr;
   if (stat(index_path, &attr) == -1)
      goto finish;

   time_t now = time(NULL);

   /* Do not delete anything if the cache has been modified in the past week */
   if (now - attr.st_mtime < 60 * 60 * 24 * 7)
      goto finish;

   delete_dir(dirname);

finish:
   ralloc_free(ctx);
}

#endif /* DETECT_OS_WINDOWS */

#endif /* ENABLE_SHADER_CACHE */
