#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <wincrypt.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace windows_player {
namespace fs = std::filesystem;

inline bool packaged() {
    // Only the packaged copy is marked as a GUI executable. Renaming it is safe.
    const auto base = reinterpret_cast<const BYTE *>(GetModuleHandleW(nullptr));
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    return pe->OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_GUI;
}

inline fs::path argument(int index) {
    int count = 0;
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    fs::path path;
    if (args && index < count) path = args[index];
    if (args) LocalFree(args);
    if (path.empty()) throw std::runtime_error("Expected a path to eboot.bin or its folder.");
    return path;
}

// The native call targets and manual fixes are specific to this executable.
inline bool compatible(const fs::path &exe) {
    constexpr std::array<BYTE, 32> expected{
        0xce,0xcd,0x62,0x5c,0x30,0x63,0x87,0x56,0x3f,0xdf,0x59,0x80,0x95,0x40,0x1b,0xfe,
        0x08,0x4f,0x33,0x18,0xb8,0xf1,0xc7,0xa2,0xda,0x60,0xde,0x20,0x1f,0x25,0x19,0x92};
    std::ifstream in(exe, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != 2100166) return false;
    std::vector<BYTE> bytes(2100166);
    if (!in.seekg(0).read(reinterpret_cast<char *>(bytes.data()), bytes.size())) return false;
    HCRYPTPROV provider{};
    HCRYPTHASH hash{};
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        throw std::runtime_error("Windows could not initialize SHA-256.");
    std::array<BYTE, 32> digest{};
    DWORD length = digest.size();
    const bool ok = CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash) &&
                    CryptHashData(hash, bytes.data(), static_cast<DWORD>(bytes.size()), 0) &&
                    CryptGetHashParam(hash, HP_HASHVAL, digest.data(), &length, 0);
    if (hash) CryptDestroyHash(hash);
    CryptReleaseContext(provider, 0);
    if (!ok) throw std::runtime_error("Windows could not verify eboot.bin.");
    return digest == expected;
}

inline std::string validate(const fs::path &root) {
    if (root.empty() || !fs::is_regular_file(root / "eboot.bin"))
        return "Select eboot.bin from your extracted Limited V (PCSG00272) installation.";
    if (!compatible(root / "eboot.bin"))
        return "Unsupported eboot.bin. This build requires the matching decrypted PCSG00272 executable.";
    for (const auto name : {"SYSTEM.cpk", "GAME.cpk", "MOVIE.cpk", "SOUND.cpk"}) {
        const auto path = root / "data" / name;
        char signature[4]{};
        std::ifstream file(path, std::ios::binary);
        if (!file.read(signature, sizeof signature) || std::string_view(signature, 4) != "CPK " ||
            fs::file_size(path) < 1024 * 1024)
            return std::string("Missing or invalid data\\") + name +
                   ". Keep the data folder beside eboot.bin.";
    }
    return {};
}

inline fs::path choose() {
    wchar_t file[32768]{};
    OPENFILENAMEW dlg{};
    dlg.lStructSize = sizeof dlg;
    dlg.lpstrTitle = L"Diabolik Port - Select Limited V (PCSG00272) eboot.bin";
    dlg.lpstrFilter = L"Game executable (eboot.bin)\0eboot.bin\0";
    dlg.lpstrFile = file;
    dlg.nMaxFile = std::size(file);
    dlg.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
    if (GetOpenFileNameW(&dlg)) return fs::path(file).parent_path();
    if (CommDlgExtendedError()) throw std::runtime_error("Cannot open the game file picker.");
    return {};
}

inline fs::path profile(bool headless) {
    if (headless) {
        const auto root = _wgetenv(L"DIABOLIK_HEADLESS_SAVE_ROOT");
        if (!root || !*root) throw std::runtime_error("Set DIABOLIK_HEADLESS_SAVE_ROOT for isolated play.");
        return fs::absolute(root);
    }
    wchar_t local[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local)))
        throw std::runtime_error("Windows could not locate Local AppData.");
    return fs::path(local) / L"Diabolik Port" / "PCSG00272" / "savedata0";
}

inline fs::path select_game(const fs::path &request, const fs::path &settings, bool interactive) {
    fs::path root;
    if (!request.empty()) {
        root = fs::absolute(request);
        if (_wcsicmp(root.filename().c_str(), L"eboot.bin") == 0) root = root.parent_path();
    } else if (!settings.empty() && !(interactive && (GetAsyncKeyState(VK_SHIFT) & 0x8000))) {
        std::ifstream in(settings, std::ios::binary);
        std::string line;
        if (std::getline(in, line)) {
            try { root = fs::path(std::u8string(line.begin(), line.end())); }
            catch (const fs::filesystem_error &) {}
            if (!root.is_absolute()) root.clear();
        }
    }
    for (;;) {
        if (!root.empty() || !interactive) {
            std::string issue;
            try { issue = validate(root); }
            catch (const fs::filesystem_error &) { issue = "Cannot access the selected game folder."; }
            if (issue.empty()) break;
            if (!interactive) throw std::runtime_error(issue);
            MessageBoxA(nullptr, issue.c_str(), "Diabolik Port", MB_OK | MB_ICONWARNING);
        }
        root = choose();
        if (root.empty()) return {};
    }
    if (!settings.empty()) {
        fs::create_directories(settings.parent_path());
        std::ofstream out(settings, std::ios::binary | std::ios::trunc);
        const auto encoded = root.u8string();
        if (!out.write(reinterpret_cast<const char *>(encoded.data()), encoded.size()).flush())
            throw std::runtime_error("Cannot save the game location. Check the profile folder permissions.");
    }
    return root;
}
} // namespace windows_player
