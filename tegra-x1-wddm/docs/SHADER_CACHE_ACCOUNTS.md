# Account-private Windows shader cache

The Windows backend first honors `MESA_SHADER_CACHE_DIR`, then the current
account's `SHGetFolderPathW(CSIDL_LOCAL_APPDATA)` result. Only
`HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)` allows a third source:

`HKLM\SOFTWARE\SwitchWOA\ShaderCacheAccounts\<effective-user-SID>\Directory`

The value must be `REG_SZ`, an absolute local directory. All ABIs read the
64-bit registry view. An impersonating thread uses its own token; a failed
thread-token lookup falls back to the process token only for `ERROR_NO_TOKEN`.
Missing, inaccessible, malformed or changing configuration leaves the cache
unavailable. It does not change GPU execution or turn a cache miss into a hit.
The backend never changes permissions, impersonates another user, or uses
the inherited SYSTEM `USERPROFILE` as the DWM account's profile.

`tools/ShaderCache-Account.ps1` provisions a new DWM-specific directory and
mapping. `-Mode Install -DwmPid <actual PID> -ReceiptPath <new JSON>` obtains
the SID from that live DWM process. It refuses existing paths or mappings.
The private root grants SYSTEM/Administrators full control and that exact
DWM SID read/write/traverse; the SID cannot delete or change the ACL of the
root. Cache children inherit Modify. The registry mapping allows the DWM SID
read access only. Existing parent and SYSTEM-profile ACLs remain unchanged.

`-Mode Inspect` checks the mapping and records current ACLs. After stopping
candidate consumers or restoring the prior accepted driver, use
`-Mode Remove -InputReceipt <install JSON> -ReceiptPath <new JSON>` to remove
only the newly provisioned root and mapping. It checks both recorded ACLs
before removal. Keep the install receipt with the selected driver when
promoting; the cache is persistent runtime state, not a temporary test stage.

The new Windows contract uses real token identity, files, worker completion
and a fresh child process; only Known Folder/registry responses are substituted.
It checks working-profile and explicit-override precedence, missing/wrong-user/
wrong-type/denied mappings, malformed paths and a configuration-size race.
This is not evidence that the actual DWM can write: hardware acceptance must
also prove a real miss, successful writer publication and a later same-key
binary import under the same build and SID.

Reference API contracts: [RegGetValueW](https://learn.microsoft.com/en-us/windows/win32/api/winreg/nf-winreg-reggetvaluew)
and [creating a DACL](https://learn.microsoft.com/en-us/windows/win32/secbp/creating-a-dacl).
