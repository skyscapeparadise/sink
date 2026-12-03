// private_files on Windows (see private_files.hpp for the contract).
//
// POSIX checks "owned by me, writable by nobody else" with st_uid and the
// group/other write bits. The Windows equivalent is the owner SID in the
// security descriptor and the DACL: the directory must be owned by the current
// user (or by Administrators, which owns objects created by an elevated
// process), and no ACE may grant write access to a broad group -- Everyone,
// Authenticated Users, Users, Interactive. %APPDATA% inherits a DACL that
// passes, so in practice this only rejects something someone has tampered
// with, which is the point.

#include "private_files.hpp"
#include "win_util.hpp"

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <memory>

namespace private_files {
namespace {

// The current user's SID, read from the process token once.
PSID current_user_sid() {
    static std::unique_ptr<BYTE[]> sid_storage = [] {
        std::unique_ptr<BYTE[]> out;
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return out;
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::unique_ptr<BYTE[]> buf(new BYTE[size]);
        if (GetTokenInformation(token, TokenUser, buf.get(), size, &size)) {
            PSID sid = reinterpret_cast<TOKEN_USER*>(buf.get())->User.Sid;
            const DWORD len = GetLengthSid(sid);
            out.reset(new BYTE[len]);
            CopySid(len, out.get(), sid);
        }
        CloseHandle(token);
        return out;
    }();
    return sid_storage.get();
}

bool sid_is(PSID sid, WELL_KNOWN_SID_TYPE type) {
    BYTE buf[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(buf);
    return CreateWellKnownSid(type, nullptr, buf, &size) && EqualSid(sid, buf);
}

constexpr ACCESS_MASK kWriteRights = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
    FILE_DELETE_CHILD | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER |
    GENERIC_WRITE | GENERIC_ALL;

// Owned by this user (or Administrators), with no allow-ACE giving a broad
// group write access.
bool private_to_user(const std::wstring& path) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
                              OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &owner, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) {
        return false;
    }
    PSID me = current_user_sid();
    bool ok = owner && me && (EqualSid(owner, me) || sid_is(owner, WinBuiltinAdministratorsSid));
    // A null DACL grants everyone everything.
    if (ok && !dacl) ok = false;
    for (DWORD i = 0; ok && i < dacl->AceCount; ++i) {
        ACE_HEADER* header = nullptr;
        if (!GetAce(dacl, i, reinterpret_cast<void**>(&header))) { ok = false; break; }
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        // An inherit-only ACE applies to children, not to this directory --
        // but the files sink writes are those children, so count it.
        auto* ace = reinterpret_cast<ACCESS_ALLOWED_ACE*>(header);
        PSID sid = &ace->SidStart;
        const bool broad = sid_is(sid, WinWorldSid) || sid_is(sid, WinAuthenticatedUserSid) ||
                           sid_is(sid, WinBuiltinUsersSid) || sid_is(sid, WinInteractiveSid);
        if (broad && (ace->Mask & kWriteRights)) ok = false;
    }
    LocalFree(sd);
    return ok;
}

bool is_directory(const std::wstring& path, bool allow_reparse) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
    return allow_reparse || !(attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}

} // namespace

std::string config_root() {
    std::string appdata;
    if (!win::get_env(L"APPDATA", appdata) || appdata.empty()) return {};
    for (char& c : appdata) if (c == '\\') c = '/';
    const std::string root = appdata + "/sink";
    const std::wstring wroot = win::widen(root);
    if (!CreateDirectoryW(wroot.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    // Like ~/.config/sink, this may be a link (a synced or redirected
    // AppData); what it leads to is what's checked.
    if (!is_directory(wroot, /*allow_reparse=*/true) || !private_to_user(wroot)) return {};
    return root;
}

bool ensure_dir(const std::string& path) {
    const std::wstring wpath = win::widen(path);
    if (!CreateDirectoryW(wpath.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    return is_directory(wpath, /*allow_reparse=*/false) && private_to_user(wpath);
}

bool write_file(const std::string& path, const std::string& content, unsigned /*mode*/) {
    const std::wstring wpath = win::widen(path);
    DeleteFileW(wpath.c_str());
    // CREATE_NEW is O_EXCL; FILE_FLAG_OPEN_REPARSE_POINT is O_NOFOLLOW.
    win::Handle file(CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) return false;
    size_t off = 0;
    while (off < content.size()) {
        DWORD wrote = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - off, 1u << 30));
        if (!WriteFile(file.h, content.data() + off, chunk, &wrote, nullptr)) return false;
        off += wrote;
    }
    return true;
}

} // namespace private_files
