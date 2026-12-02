/* SPDX-License-Identifier: MIT */
/* Real cache files, workers and fresh-process reads. Only Known Folder and
 * registry reads are substituted; token/SID lookup uses the actual process.
 * No machine registry, impersonation or filesystem ACL changes are made.
 */
#include <windows.h>
#include <shlobj.h>
#include <sddl.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "account cache:%u: %s (%lu)\n", __LINE__, #x, GetLastError()); exit(1); } } while (0)
static HRESULT profile_result = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
static wchar_t known_profile[MAX_PATH], configured[MAX_PATH], expected_key[256];
static DWORD policy_error;
static unsigned profile_queries, policy_queries;
static bool wrong_account, grow_value;

static HRESULT WINAPI
profile_folder(HWND window, int folder, HANDLE token, DWORD flags, LPWSTR path)
{
   CHECK(!window && !token && folder == (CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE) &&
         flags == SHGFP_TYPE_CURRENT);
   ++profile_queries;
   if (SUCCEEDED(profile_result)) wcscpy(path, known_profile);
   return profile_result;
}

static LSTATUS WINAPI
read_policy(HKEY root, LPCWSTR key, LPCWSTR value, DWORD flags, LPDWORD type,
            PVOID data, LPDWORD bytes)
{
   ++policy_queries;
   CHECK(root == HKEY_LOCAL_MACHINE && !wcscmp(key, expected_key));
   CHECK(!wcscmp(value, L"Directory") && !type);
   CHECK(flags == (RRF_RT_REG_SZ | RRF_NOEXPAND | RRF_SUBKEY_WOW6464KEY));
   if (wrong_account) return ERROR_FILE_NOT_FOUND;
   if (policy_error) return policy_error;
   DWORD needed = (wcslen(configured) + 1) * sizeof(wchar_t);
   if (data && (grow_value || *bytes < needed)) return ERROR_MORE_DATA;
   if (data) memcpy(data, configured, needed);
   *bytes = needed;
   return ERROR_SUCCESS;
}
#define SHGetFolderPathW profile_folder
#define RegGetValueW read_policy
#include "../disk_cache_win32.c"
#undef SHGetFolderPathW
#undef RegGetValueW

static const char payload[] = "account-private-shader-cache";
static struct disk_cache *
open_cache(cache_key key)
{
   struct disk_cache *cache = disk_cache_create_custom("account-test", "v1", 0,
                                                       "account-profile", 8192);
   CHECK(cache);
   disk_cache_compute_key(cache, "shader", 6, key);
   return cache;
}
static void
expect_hit(struct disk_cache *cache, const cache_key key)
{
   size_t size = 0;
   void *value = disk_cache_get(cache, key, &size);
   CHECK(value && size == sizeof(payload) && !memcmp(value, payload, size));
   free(value);
}
static void
put_and_read(void)
{
   cache_key key;
   struct disk_cache *cache = open_cache(key);
   CHECK(cache->bytes && cache->path);
   disk_cache_put(cache, key, payload, sizeof(payload), NULL);
   disk_cache_wait_for_idle(cache);
   expect_hit(cache, key);
   disk_cache_destroy(cache);
}
static void
expect_unavailable(void)
{
   cache_key key;
   struct disk_cache *cache = open_cache(key);
   CHECK(!cache->bytes && !cache->path);
   disk_cache_put(cache, key, payload, sizeof(payload), NULL);
   disk_cache_wait_for_idle(cache);
   size_t size = 1;
   CHECK(!disk_cache_get(cache, key, &size) && !size);
   disk_cache_destroy(cache);
}
static void
child_read(void)
{
   wchar_t exe[MAX_PATH], command[MAX_PATH + 32];
   CHECK(GetModuleFileNameW(NULL, exe, ARRAY_SIZE(exe)) > 0);
   CHECK(swprintf(command, ARRAY_SIZE(command), L"\"%ls\" --read", exe) > 0);
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION process = {0};
   CHECK(CreateProcessW(exe, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
   CHECK(WaitForSingleObject(process.hProcess, 30000) == WAIT_OBJECT_0);
   DWORD result;
   CHECK(GetExitCodeProcess(process.hProcess, &result) && !result);
   CloseHandle(process.hThread); CloseHandle(process.hProcess);
}

int
main(int argc, char **argv)
{
   HANDLE token;
   CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
   struct { TOKEN_USER user; BYTE sid[SECURITY_MAX_SID_SIZE]; } info;
   DWORD size;
   CHECK(GetTokenInformation(token, TokenUser, &info, sizeof(info), &size));
   wchar_t *sid;
   CHECK(ConvertSidToStringSidW(info.user.User.Sid, &sid));
   CHECK(swprintf(expected_key, ARRAY_SIZE(expected_key),
                  L"SOFTWARE\\SwitchWOA\\ShaderCacheAccounts\\%ls", sid) > 0);
   LocalFree(sid); CloseHandle(token);
   if (argc == 2 && !strcmp(argv[1], "--read")) {
      CHECK(GetEnvironmentVariableW(L"MESA_ACCOUNT_TEST_DIR", configured, ARRAY_SIZE(configured)) > 0);
      cache_key key;
      struct disk_cache *cache = open_cache(key);
      expect_hit(cache, key);
      disk_cache_destroy(cache);
      puts("PASS: same-account cache hit in fresh process");
      return 0;
   }
   CHECK(argc == 1);
   wchar_t temp[MAX_PATH], root[MAX_PATH];
   CHECK(GetTempPathW(ARRAY_SIZE(temp), temp));
   CHECK(swprintf(root, ARRAY_SIZE(root), L"%lsaccount-cache-%lu-%llu-\u7f13\u5b58",
                  temp, GetCurrentProcessId(), (unsigned long long)GetTickCount64()) > 0);
   CHECK(CreateDirectoryW(root, NULL));
   CHECK(swprintf(configured, ARRAY_SIZE(configured), L"%ls\\account", root) > 0);
   CHECK(swprintf(known_profile, ARRAY_SIZE(known_profile), L"%ls\\known", root) > 0);
   CHECK(SetEnvironmentVariableW(L"MESA_ACCOUNT_TEST_DIR", configured));
   CHECK(SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DISABLE", L"false"));
   CHECK(SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DIR", NULL));

   profile_result = S_OK;
   put_and_read();
   CHECK(!policy_queries && GetFileAttributesW(configured) == INVALID_FILE_ATTRIBUTES);
   puts("PASS: working profile never consults account policy");

   profile_result = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
   put_and_read();
   child_read();
   puts("PASS: actual token SID and 64-bit mapping persist across processes");

   wrong_account = true; expect_unavailable(); wrong_account = false;
   policy_error = ERROR_FILE_NOT_FOUND; expect_unavailable();
   policy_error = ERROR_UNSUPPORTED_TYPE; expect_unavailable();
   policy_error = ERROR_ACCESS_DENIED; expect_unavailable();
   policy_error = 0;
   puts("PASS: other account, absent, wrong-type and denied mappings stay misses");

   grow_value = true; expect_unavailable(); grow_value = false;
   wcscpy(configured, L"relative\\directory"); expect_unavailable();
   wcscpy(configured, L"%USERPROFILE%\\cache"); expect_unavailable();
   wcscpy(configured, L""); expect_unavailable();
   puts("PASS: raced, relative, unexpanded and empty mappings are rejected");

   unsigned queries = policy_queries;
   profile_result = E_ACCESSDENIED; expect_unavailable();
   CHECK(policy_queries == queries);
   puts("PASS: profile access denial is not bypassed");

   wchar_t *override = join_path(root, L"override"); CHECK(override);
   CHECK(SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DIR", override));
   unsigned folders = profile_queries;
   put_and_read();
   CHECK(profile_queries == folders && policy_queries == queries);
   puts("PASS: explicit cache override remains authoritative; no GPU execution");
   free(override);
   return 0;
}
