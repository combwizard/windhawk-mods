// ==WindhawkMod==
// @id              window-icon-rules
// @name            Per-project window icons
// @description     Gives each window of chosen programs its own icon, based on the project name in its title
// @version         0.4
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lgdiplus -lgdi32
// @license         MIT
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Per-project window icons

Gives every window of the chosen programs (by default VS Code) its own icon,
picked from the project name at the start of the window title. Each project
gets a coloured square with its initials. The colour is the project's
[Peacock](https://marketplace.visualstudio.com/items?itemName=johnpapa.vscode-peacock)
colour when it has one, so the icon matches the window; otherwise it is
derived from the name, so a project always gets the same icon. Specific
projects can use an `.ico` file or a fixed colour instead.

The icon is set on the window itself, so it shows in Alt+Tab, in the window's
title bar and, together with **Disable grouping on the taskbar**, on the
taskbar button.

## Setup for VS Code

1. Put the folder name first in the VS Code window title (user settings):
   `"window.title": "${rootName}${separator}${activeEditorShort}"`
2. To give each VS Code window its own taskbar button with this icon, use the
   **Disable grouping on the taskbar** mod with:
   - Grouping mode: *Inverse: Only disable grouping if excluded*
   - Excluded programs: `Code.exe`
   - Use window icons exceptions: `Code.exe`

## Notes

- A window shows the program's own icon until its title contains a project
  name (for example while VS Code is still loading a folder), and for titles
  listed under *Ignored names*.
- Windows showing the same project get the same icon.
- Tags VS Code adds after the name, such as `[SSH: host]` or `(Workspace)`,
  are left out of the initials, so `tools [SSH: server]` gets "To".
- A per-project override can set the letters (up to 3), the colour, or an
  `.ico` file. Its project name must match the title exactly, tags included,
  for example `tools [SSH: server]`.
- Every 10 seconds the mod checks that its windows still show their icon, and
  sets it again if the program replaced it or the icon was lost.
- A changed Peacock colour is picked up the next time the window's title
  changes, for example when you switch to another file.
- Peacock colours are read for local folders and `.code-workspace` files;
  remote windows (SSH, WSL, containers) get an automatic colour.
- When the mod is disabled, the original icons are put back.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- programs: [Code.exe]
  $name: Programs
  $description: >-
    Process names or full paths whose windows get per-project icons.
- titleSeparator: " - "
  $name: Title separator
  $description: >-
    The project name is the part of the window title before the first
    occurrence of this text. Leave empty to use the whole title.
- ignoredNames: [Visual Studio Code, Welcome]
  $name: Ignored names
  $description: >-
    Project names that keep the program's own icon, such as the title a window
    has while it is still loading.
- generateIcons: true
  $name: Generate icons
  $description: >-
    Draw a coloured square with the project's initials for every project that
    has no icon file below.
- peacockColors: true
  $name: Use Peacock colours
  $description: >-
    Colour generated icons like the project's VS Code window, read from
    "peacock.color" (or the title bar colour) in the folder's
    .vscode\settings.json. Projects without one get an automatic colour.
- workspaceStorage: "%APPDATA%\\Code\\User\\workspaceStorage"
  $name: VS Code workspace storage folder
  $description: >-
    Where VS Code records the folders it has opened, used to find a project's
    folder from its name. For VS Code Insiders, use
    %APPDATA%\Code - Insiders\User\workspaceStorage.
- letters: "2"
  $name: Letters on generated icons
  $options:
  - 1: One
  - 2: Two
- overrides:
  - - name: example-project
      $name: Project name
    - icon: ""
      $name: Icon file
      $description: Full path to an .ico file. Leave empty for a generated icon.
    - color: ""
      $name: Colour
      $description: >-
        Background colour of the generated icon as #RRGGBB. Leave empty for the
        automatic colour.
    - text: ""
      $name: Letters
      $description: >-
        Up to 3 characters to show on the generated icon instead of the
        project's initials, used exactly as typed. Leave empty for the initials.
  $name: Per-project overrides
*/
// ==/WindhawkModSettings==

#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// GDI+ needs min/max; provide them in case the Windows macros are disabled.
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>

constexpr UINT WM_APP_DRAIN = WM_APP + 1;
constexpr UINT WM_APP_RELOAD = WM_APP + 2;
constexpr UINT WM_APP_STOP = WM_APP + 3;

constexpr int kBigIconSize = 64;
constexpr int kSmallIconSize = 32;
constexpr UINT kSendTimeoutMs = 500;
constexpr UINT kRecheckMs = 10000;

struct Override {
    std::wstring nameUpper;
    std::wstring iconPath;
    bool hasColor = false;
    COLORREF color = 0;
    std::wstring text;  // replaces the initials when not empty
};

struct {
    std::unordered_set<std::wstring> programsUpper;
    std::wstring separator;
    std::unordered_set<std::wstring> ignoredUpper;
    bool generateIcons = true;
    bool peacockColors = true;
    std::wstring workspaceStorage;
    int letters = 2;
    std::vector<Override> overrides;
} g_settings;

struct IconPair {
    HICON big = nullptr;
    HICON small = nullptr;
};

// The settings file an icon's colour was read from, and its write time, so a
// changed colour is noticed.
struct IconSource {
    std::wstring file;
    ULONGLONG time = 0;

    bool operator==(const IconSource&) const = default;
};

struct CachedIcon {
    IconPair icons;
    IconSource source;
};

struct WindowState {
    DWORD pid = 0;
    bool managed = false;
    bool changed = false;
    HICON currentBig = nullptr;
    HICON origBig = nullptr;
    HICON origSmall = nullptr;
};

// A VS Code folder or workspace, found in workspaceStorage.
struct KnownProject {
    std::wstring settingsFile;
    ULONGLONG lastUsed = 0;
};

constexpr DWORD kIndexRescanMs = 5000;

// All of the state below is only touched by the worker thread.
std::unordered_map<HWND, WindowState> g_windows;
std::unordered_map<std::wstring, CachedIcon> g_iconCache;  // key: upper name
// Replaced icons stay alive until a reload, as windows may still show them.
std::vector<IconPair> g_retiredIcons;
std::unordered_map<std::wstring, KnownProject> g_projects;  // key: upper name
bool g_projectsScanned = false;
DWORD g_projectsScanTick = 0;
std::unordered_set<HWND> g_pending;
bool g_drainPosted = false;

HANDLE g_thread = nullptr;
DWORD g_threadId = 0;
HANDLE g_readyEvent = nullptr;
ULONG_PTR g_gdiplusToken = 0;

// ---------------------------------------------------------------------------
// String helpers

std::wstring ToUpper(const std::wstring& s) {
    std::wstring r = s;
    if (!r.empty()) {
        LCMapStringEx(LOCALE_NAME_USER_DEFAULT, LCMAP_UPPERCASE, r.data(),
                      static_cast<int>(r.size()), r.data(),
                      static_cast<int>(r.size()), nullptr, nullptr, 0);
    }
    return r;
}

std::wstring Trim(const std::wstring& s) {
    size_t start = 0;
    size_t end = s.size();
    // Also drop VS Code's unsaved-changes dot if a custom title shows it.
    while (start < end && (iswspace(s[start]) || s[start] == L'\x25CF')) {
        start++;
    }
    while (end > start && iswspace(s[end - 1])) {
        end--;
    }
    return s.substr(start, end - start);
}

bool ParseColor(const std::wstring& text, COLORREF* color) {
    std::wstring s = Trim(text);
    if (!s.empty() && s[0] == L'#') {
        s = s.substr(1);
    }
    if (s.size() != 6) {
        return false;
    }
    for (wchar_t c : s) {
        if (!iswxdigit(c)) {
            return false;
        }
    }
    unsigned long v = wcstoul(s.c_str(), nullptr, 16);
    *color = RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
    return true;
}

// Initials of a project name: "my-cool_app" -> "MC", "tools" -> "To".
// The name without trailing tags such as "[SSH: host]", "[WSL: Ubuntu]" or
// "(Workspace)", which VS Code adds to remote and workspace windows.
std::wstring WithoutTags(const std::wstring& name) {
    std::wstring s = Trim(name);
    while (s.size() > 1) {
        wchar_t last = s.back();
        wchar_t open = last == L']' ? L'[' : last == L')' ? L'(' : 0;
        size_t pos = open ? s.rfind(open) : std::wstring::npos;
        if (pos == std::wstring::npos || pos == 0) {
            break;
        }
        std::wstring rest = Trim(s.substr(0, pos));
        if (rest.empty()) {
            break;
        }
        s = std::move(rest);
    }
    return s;
}

std::wstring Initials(const std::wstring& fullName, int letters) {
    std::wstring name = WithoutTags(fullName);
    std::vector<wchar_t> wordStarts;
    std::wstring firstWord;
    bool newWord = true;
    for (wchar_t c : name) {
        if (iswalnum(c)) {
            if (newWord) {
                wordStarts.push_back(c);
            }
            if (wordStarts.size() == 1) {
                firstWord += c;
            }
            newWord = false;
        } else {
            newWord = true;
        }
    }

    if (wordStarts.empty()) {
        return name.empty() ? L"?" : std::wstring(1, name[0]);
    }

    std::wstring r(1, static_cast<wchar_t>(towupper(wordStarts[0])));
    if (letters >= 2) {
        if (wordStarts.size() >= 2) {
            r += static_cast<wchar_t>(towupper(wordStarts[1]));
        } else if (firstWord.size() >= 2) {
            r += static_cast<wchar_t>(towlower(firstWord[1]));
        }
    }
    return r;
}

// ---------------------------------------------------------------------------
// Icons

COLORREF HslToRgb(double h, double s, double l) {
    auto channel = [&](double n) {
        double k = std::fmod(n + h / 30.0, 12.0);
        double a = s * (std::min)(l, 1.0 - l);
        double v =
            l - a * (std::max)(-1.0, (std::min)({k - 3.0, 9.0 - k, 1.0}));
        return static_cast<BYTE>(std::lround(v * 255.0));
    };
    return RGB(channel(0), channel(8), channel(4));
}

// A stable colour per name: FNV-1a hash -> hue, with a little variation in
// saturation and lightness. Lightness stays dark enough for white text.
COLORREF ColorForName(const std::wstring& nameUpper) {
    DWORD hash = 2166136261u;
    for (wchar_t c : nameUpper) {
        hash ^= static_cast<DWORD>(c);
        hash *= 16777619u;
    }
    double hue = hash % 360;
    double sat = 0.55 + ((hash >> 9) % 20) / 100.0;
    double light = 0.38 + ((hash >> 17) % 10) / 100.0;
    return HslToRgb(hue, sat, light);
}

// Dark text on light backgrounds, white text otherwise.
COLORREF TextColorFor(COLORREF bg) {
    double luma = 0.2126 * GetRValue(bg) + 0.7152 * GetGValue(bg) +
                  0.0722 * GetBValue(bg);
    return luma > 150 ? RGB(0x15, 0x20, 0x2B) : RGB(0xFF, 0xFF, 0xFF);
}

HICON GenerateIcon(int size, COLORREF bg, const std::wstring& text) {
    COLORREF fg = TextColorFor(bg);
    Gdiplus::Bitmap bitmap(size, size, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&bitmap);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        Gdiplus::REAL inset = size / 16.0f;
        Gdiplus::REAL w = size - 2 * inset;
        Gdiplus::REAL d = w * 0.44f;  // corner diameter

        Gdiplus::GraphicsPath path;
        path.AddArc(inset, inset, d, d, 180, 90);
        path.AddArc(inset + w - d, inset, d, d, 270, 90);
        path.AddArc(inset + w - d, inset + w - d, d, d, 0, 90);
        path.AddArc(inset, inset + w - d, d, d, 90, 90);
        path.CloseFigure();

        Gdiplus::SolidBrush fill(
            Gdiplus::Color(255, GetRValue(bg), GetGValue(bg), GetBValue(bg)));
        g.FillPath(&fill, &path);

        Gdiplus::REAL fontPx =
            w * (text.size() >= 3 ? 0.36f : text.size() == 2 ? 0.50f : 0.66f);
        Gdiplus::FontFamily family(L"Segoe UI");
        Gdiplus::Font font(&family, fontPx, Gdiplus::FontStyleBold,
                           Gdiplus::UnitPixel);
        Gdiplus::StringFormat format;
        format.SetAlignment(Gdiplus::StringAlignmentCenter);
        format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        Gdiplus::SolidBrush textBrush(
            Gdiplus::Color(255, GetRValue(fg), GetGValue(fg), GetBValue(fg)));
        Gdiplus::RectF rect(inset, inset, w, w);
        g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, rect,
                     &format, &textBrush);
    }

    HICON icon = nullptr;
    if (bitmap.GetHICON(&icon) != Gdiplus::Ok) {
        return nullptr;
    }
    return icon;
}

HICON LoadIconFile(const std::wstring& path, int size) {
    return static_cast<HICON>(LoadImageW(nullptr, path.c_str(), IMAGE_ICON,
                                         size, size, LR_LOADFROMFILE));
}

void DestroyIconPair(IconPair& pair) {
    if (pair.big) {
        DestroyIcon(pair.big);
    }
    if (pair.small) {
        DestroyIcon(pair.small);
    }
    pair = {};
}

// False once an icon has been destroyed, which can leave a window pointing at
// a handle that no longer draws anything.
bool IconExists(HICON icon) {
    ICONINFO info;
    if (!GetIconInfo(icon, &info)) {
        return false;
    }
    if (info.hbmColor) {
        DeleteObject(info.hbmColor);
    }
    if (info.hbmMask) {
        DeleteObject(info.hbmMask);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Peacock colours: project name -> folder (via VS Code's workspaceStorage) ->
// .vscode\settings.json -> colour.

ULONGLONG FileWriteTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    return (static_cast<ULONGLONG>(data.ftLastWriteTime.dwHighDateTime)
            << 32) |
           data.ftLastWriteTime.dwLowDateTime;
}

// Reads a small text file as raw bytes; "" if missing or over 1 MB.
std::string ReadSmallFile(const std::wstring& path) {
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return "";
    }

    std::string data;
    LARGE_INTEGER size;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
        size.QuadPart <= 1024 * 1024) {
        data.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, data.data(), static_cast<DWORD>(data.size()),
                      &read, nullptr)) {
            read = 0;
        }
        data.resize(read);
    }

    CloseHandle(file);
    return data;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return L"";
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                  static_cast<int>(s.size()), nullptr, 0);
    std::wstring r(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                        r.data(), len);
    return r;
}

// The string value of "key": "value" in JSON text; "" if absent. Good enough
// for VS Code's settings files, which don't escape these values.
std::string JsonStringValue(const std::string& json, const std::string& key) {
    std::string quoted = "\"" + key + "\"";
    size_t pos = json.find(quoted);
    if (pos == std::string::npos) {
        return "";
    }
    pos = json.find_first_not_of(" \t\r\n", pos + quoted.size());
    if (pos == std::string::npos || json[pos] != ':') {
        return "";
    }
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos || json[pos] != '"') {
        return "";
    }
    size_t end = json.find('"', pos + 1);
    if (end == std::string::npos) {
        return "";
    }
    return json.substr(pos + 1, end - pos - 1);
}

// "file:///c%3A/Users/u/my-project" -> "c:\Users\u\my-project"; "" for
// anything that isn't a local file URI (e.g. remote folders).
std::wstring FileUriToPath(const std::string& uri) {
    const std::string prefix = "file:///";
    if (uri.compare(0, prefix.size(), prefix) != 0) {
        return L"";
    }

    std::string decoded;
    for (size_t i = prefix.size(); i < uri.size(); i++) {
        if (uri[i] == '%' && i + 2 < uri.size() && isxdigit(uri[i + 1]) &&
            isxdigit(uri[i + 2])) {
            decoded += static_cast<char>(
                std::stoi(uri.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            decoded += uri[i] == '/' ? '\\' : uri[i];
        }
    }
    return Utf8ToWide(decoded);
}

// Rebuilds g_projects: every local folder or .code-workspace file VS Code has
// opened, keyed by the name it shows in the title. When two share a name, the
// most recently used one wins.
void ScanProjects() {
    g_projects.clear();
    g_projectsScanned = true;
    g_projectsScanTick = GetTickCount();

    WCHAR dir[MAX_PATH];
    if (!ExpandEnvironmentStringsW(g_settings.workspaceStorage.c_str(), dir,
                                   ARRAYSIZE(dir))) {
        return;
    }

    std::wstring root = dir;
    WIN32_FIND_DATAW find;
    HANDLE handle = FindFirstFileW((root + L"\\*").c_str(), &find);
    if (handle == INVALID_HANDLE_VALUE) {
        Wh_Log(L"Can't read workspace storage: %s", root.c_str());
        return;
    }

    do {
        if (!(find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            find.cFileName[0] == L'.') {
            continue;
        }

        std::wstring entry = root + L"\\" + find.cFileName;
        std::string json = ReadSmallFile(entry + L"\\workspace.json");

        std::wstring name;
        std::wstring settingsFile;
        if (std::wstring folder = FileUriToPath(JsonStringValue(json, "folder"));
            !folder.empty()) {
            name = folder.substr(folder.find_last_of(L'\\') + 1);
            settingsFile = folder + L"\\.vscode\\settings.json";
        } else if (std::wstring workspace =
                       FileUriToPath(JsonStringValue(json, "workspace"));
                   !workspace.empty()) {
            // VS Code titles a multi-root workspace "<name> (Workspace)".
            name = workspace.substr(workspace.find_last_of(L'\\') + 1);
            const std::wstring ext = L".code-workspace";
            if (name.size() > ext.size() &&
                ToUpper(name.substr(name.size() - ext.size())) ==
                    ToUpper(ext)) {
                name.resize(name.size() - ext.size());
            }
            name += L" (Workspace)";
            settingsFile = workspace;
        }

        if (name.empty()) {
            continue;
        }

        ULONGLONG lastUsed = FileWriteTime(entry + L"\\state.vscdb");
        if (!lastUsed) {
            lastUsed = FileWriteTime(entry + L"\\workspace.json");
        }

        std::wstring key = ToUpper(name);
        auto it = g_projects.find(key);
        if (it == g_projects.end() || it->second.lastUsed < lastUsed) {
            g_projects[key] = {settingsFile, lastUsed};
        }
    } while (FindNextFileW(handle, &find));

    FindClose(handle);
    Wh_Log(L"Found %zu VS Code projects", g_projects.size());
}

// The settings file holding a project's Peacock colour, or "".
std::wstring FindProjectSettings(const std::wstring& nameUpper) {
    auto it = g_projects.find(nameUpper);
    // A project opened for the first time isn't known yet: rescan, but not
    // more often than every few seconds.
    if (it == g_projects.end() &&
        (!g_projectsScanned ||
         GetTickCount() - g_projectsScanTick > kIndexRescanMs)) {
        ScanProjects();
        it = g_projects.find(nameUpper);
    }
    return it == g_projects.end() ? L"" : it->second.settingsFile;
}

// The window colour set for the project: Peacock's own setting first, then the
// title bar and activity bar colours it (or the user) put in place.
bool ReadProjectColor(const std::wstring& settingsFile, COLORREF* color) {
    std::string json = ReadSmallFile(settingsFile);
    for (const char* key : {"peacock.color", "titleBar.activeBackground",
                            "activityBar.background"}) {
        std::string value = JsonStringValue(json, key);
        // "#RRGGBB", or "#RRGGBBAA" with the alpha ignored.
        if (value.size() >= 7 && ParseColor(Utf8ToWide(value.substr(0, 7)),
                                            color)) {
            return true;
        }
    }
    return false;
}

// Returns the icons for a project name, or nullptr if it keeps its own icon.
const IconPair* GetIconsForName(const std::wstring& name,
                                const std::wstring& nameUpper) {
    const Override* match = nullptr;
    for (const auto& o : g_settings.overrides) {
        if (o.nameUpper == nameUpper) {
            match = &o;
            break;
        }
    }

    // Where the colour would come from now; a change means a new icon.
    IconSource source;
    bool usesIconFile = match && !match->iconPath.empty();
    bool usesFixedColor = match && match->hasColor;
    if (!usesIconFile && !usesFixedColor && g_settings.peacockColors) {
        source.file = FindProjectSettings(nameUpper);
        if (!source.file.empty()) {
            source.time = FileWriteTime(source.file);
        }
    }

    if (auto it = g_iconCache.find(nameUpper); it != g_iconCache.end()) {
        IconPair& cached = it->second.icons;
        bool alive = !cached.big || (IconExists(cached.big) &&
                                     IconExists(cached.small));
        if (alive && it->second.source == source) {
            return cached.big ? &cached : nullptr;
        }
        if (alive) {
            g_retiredIcons.push_back(cached);
        } else {
            // Destroyed behind our back: make new ones, free what is left.
            Wh_Log(L"Cached icon no longer exists, regenerating: %s",
                   name.c_str());
            DestroyIconPair(cached);
        }
        g_iconCache.erase(it);
    }

    IconPair pair;
    if (match && !match->iconPath.empty()) {
        pair.big = LoadIconFile(match->iconPath, kBigIconSize);
        pair.small = LoadIconFile(match->iconPath, kSmallIconSize);
        if (!pair.big || !pair.small) {
            Wh_Log(L"Couldn't load icon file: %s", match->iconPath.c_str());
            DestroyIconPair(pair);
        }
    }

    if (!pair.big && (g_settings.generateIcons || match)) {
        COLORREF color;
        if (usesFixedColor) {
            color = match->color;
        } else if (source.file.empty() ||
                   !ReadProjectColor(source.file, &color)) {
            color = ColorForName(nameUpper);
        }
        std::wstring text = match && !match->text.empty()
                                ? match->text
                                : Initials(name, g_settings.letters);
        pair.big = GenerateIcon(kBigIconSize, color, text);
        pair.small = GenerateIcon(kSmallIconSize, color, text);
        if (!pair.big || !pair.small) {
            Wh_Log(L"Couldn't generate an icon for: %s", name.c_str());
            DestroyIconPair(pair);
        }
    }

    // Negative results are cached too (big == nullptr).
    auto [it, inserted] =
        g_iconCache.emplace(nameUpper, CachedIcon{pair, std::move(source)});
    return it->second.icons.big ? &it->second.icons : nullptr;
}

// ---------------------------------------------------------------------------
// Windows

HICON GetWindowIconHandle(HWND hWnd, WPARAM type) {
    DWORD_PTR result = 0;
    if (!SendMessageTimeoutW(hWnd, WM_GETICON, type, 0, SMTO_ABORTIFHUNG,
                             kSendTimeoutMs, &result)) {
        return nullptr;
    }
    return reinterpret_cast<HICON>(result);
}

void SetWindowIconHandle(HWND hWnd, WPARAM type, HICON icon) {
    SendMessageTimeoutW(hWnd, WM_SETICON, type, reinterpret_cast<LPARAM>(icon),
                        SMTO_ABORTIFHUNG, kSendTimeoutMs, nullptr);
}

bool IsManagedProcess(DWORD pid) {
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return false;
    }

    WCHAR path[MAX_PATH];
    DWORD size = ARRAYSIZE(path);
    bool ok = QueryFullProcessImageNameW(process, 0, path, &size);
    CloseHandle(process);
    if (!ok) {
        return false;
    }

    std::wstring pathUpper = ToUpper(std::wstring(path, size));
    if (g_settings.programsUpper.contains(pathUpper)) {
        return true;
    }

    size_t slash = pathUpper.find_last_of(L'\\');
    return slash != std::wstring::npos &&
           g_settings.programsUpper.contains(pathUpper.substr(slash + 1));
}

// The project name from the window title, or "" if there is none.
std::wstring ProjectName(HWND hWnd) {
    // For another process's window, GetWindowText reads the cached caption
    // without sending a message, so it can't block on a hung window.
    WCHAR buffer[512];
    int len = GetWindowTextW(hWnd, buffer, ARRAYSIZE(buffer));
    std::wstring title(buffer, (std::max)(len, 0));

    size_t pos = g_settings.separator.empty()
                     ? std::wstring::npos
                     : title.find(g_settings.separator);
    std::wstring name = Trim(pos == std::wstring::npos ? title
                                                       : title.substr(0, pos));
    if (name.empty() || g_settings.ignoredUpper.contains(ToUpper(name))) {
        return L"";
    }
    return name;
}

void RestoreWindow(HWND hWnd, WindowState& state) {
    if (!state.changed) {
        return;
    }
    SetWindowIconHandle(hWnd, ICON_BIG, state.origBig);
    SetWindowIconHandle(hWnd, ICON_SMALL, state.origSmall);
    state.changed = false;
}

void ProcessWindow(HWND hWnd) {
    auto it = g_windows.find(hWnd);

    if (!IsWindow(hWnd)) {
        if (it != g_windows.end()) {
            g_windows.erase(it);
        }
        return;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hWnd, &pid);

    // A reused window handle belongs to a different process.
    if (it != g_windows.end() && it->second.pid != pid) {
        g_windows.erase(it);
        it = g_windows.end();
    }

    if (it == g_windows.end()) {
        WindowState state;
        state.pid = pid;
        state.managed = IsManagedProcess(pid);
        it = g_windows.emplace(hWnd, std::move(state)).first;
    }

    WindowState& state = it->second;
    if (!state.managed || !IsWindowVisible(hWnd) ||
        GetWindow(hWnd, GW_OWNER)) {
        return;
    }

    // Looked up on every title change (cheap when cached), so a changed
    // Peacock colour shows up the next time the window's title changes.
    std::wstring name = ProjectName(hWnd);
    const IconPair* icons =
        name.empty() ? nullptr : GetIconsForName(name, ToUpper(name));
    if (!icons) {
        RestoreWindow(hWnd, state);
        state.currentBig = nullptr;
        return;
    }

    // Skip only when the window still shows our icon: the program can set its
    // own icon again, and then it has to be replaced again.
    if (icons->big == state.currentBig &&
        GetWindowIconHandle(hWnd, ICON_BIG) == icons->big) {
        return;
    }
    state.currentBig = icons->big;

    if (!state.changed) {
        state.origBig = GetWindowIconHandle(hWnd, ICON_BIG);
        state.origSmall = GetWindowIconHandle(hWnd, ICON_SMALL);
        state.changed = true;
    }

    SetWindowIconHandle(hWnd, ICON_BIG, icons->big);
    SetWindowIconHandle(hWnd, ICON_SMALL, icons->small);
    Wh_Log(L"Icon set for %s (window %p)", name.c_str(), hWnd);
}

void QueueWindow(HWND hWnd) {
    g_pending.insert(hWnd);
    if (!g_drainPosted) {
        g_drainPosted = true;
        PostThreadMessageW(GetCurrentThreadId(), WM_APP_DRAIN, 0, 0);
    }
}

void DrainPending() {
    g_drainPosted = false;
    // Work is queued rather than done in the event callback, because the
    // messages sent here let further events arrive while we wait.
    while (!g_pending.empty()) {
        std::vector<HWND> batch(g_pending.begin(), g_pending.end());
        g_pending.clear();
        for (HWND hWnd : batch) {
            ProcessWindow(hWnd);
        }
    }
}

// Checks again every window we gave an icon, in case it lost it without its
// title changing.
void QueueManagedWindows() {
    for (const auto& [hWnd, state] : g_windows) {
        if (state.changed) {
            QueueWindow(hWnd);
        }
    }
}

void QueueAllWindows() {
    EnumWindows(
        [](HWND hWnd, LPARAM) -> BOOL {
            QueueWindow(hWnd);
            return TRUE;
        },
        0);
}

void CALLBACK WinEventProc(HWINEVENTHOOK,
                           DWORD event,
                           HWND hWnd,
                           LONG idObject,
                           LONG idChild,
                           DWORD,
                           DWORD) {
    if (!hWnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) {
        return;
    }

    if (event == EVENT_OBJECT_DESTROY) {
        if (g_windows.contains(hWnd)) {
            QueueWindow(hWnd);
        }
        return;
    }

    if (GetAncestor(hWnd, GA_ROOT) == hWnd) {
        QueueWindow(hWnd);
    }
}

// ---------------------------------------------------------------------------
// Settings

void LoadStringList(PCWSTR format, std::unordered_set<std::wstring>* out) {
    out->clear();
    for (int i = 0;; i++) {
        PCWSTR value = Wh_GetStringSetting(format, i);
        std::wstring item = Trim(value);
        bool hasValue = *value;
        Wh_FreeStringSetting(value);
        if (!hasValue) {
            break;
        }
        if (!item.empty()) {
            out->insert(ToUpper(item));
        }
    }
}

void LoadSettings() {
    LoadStringList(L"programs[%d]", &g_settings.programsUpper);
    LoadStringList(L"ignoredNames[%d]", &g_settings.ignoredUpper);

    PCWSTR separator = Wh_GetStringSetting(L"titleSeparator");
    g_settings.separator = separator;
    Wh_FreeStringSetting(separator);

    g_settings.generateIcons = Wh_GetIntSetting(L"generateIcons");
    g_settings.peacockColors = Wh_GetIntSetting(L"peacockColors");

    PCWSTR workspaceStorage = Wh_GetStringSetting(L"workspaceStorage");
    g_settings.workspaceStorage = Trim(workspaceStorage);
    Wh_FreeStringSetting(workspaceStorage);
    g_projectsScanned = false;

    PCWSTR letters = Wh_GetStringSetting(L"letters");
    g_settings.letters = wcscmp(letters, L"1") == 0 ? 1 : 2;
    Wh_FreeStringSetting(letters);

    g_settings.overrides.clear();
    for (int i = 0;; i++) {
        PCWSTR name = Wh_GetStringSetting(L"overrides[%d].name", i);
        std::wstring nameTrimmed = Trim(name);
        bool hasName = *name;
        Wh_FreeStringSetting(name);
        if (!hasName) {
            break;
        }
        if (nameTrimmed.empty()) {
            continue;
        }

        Override o;
        o.nameUpper = ToUpper(nameTrimmed);

        PCWSTR icon = Wh_GetStringSetting(L"overrides[%d].icon", i);
        o.iconPath = Trim(icon);
        Wh_FreeStringSetting(icon);

        PCWSTR color = Wh_GetStringSetting(L"overrides[%d].color", i);
        o.hasColor = *color && ParseColor(color, &o.color);
        Wh_FreeStringSetting(color);

        PCWSTR text = Wh_GetStringSetting(L"overrides[%d].text", i);
        o.text = Trim(text).substr(0, 3);
        Wh_FreeStringSetting(text);

        g_settings.overrides.push_back(std::move(o));
    }
}

void RestoreAllWindows() {
    for (auto& [hWnd, state] : g_windows) {
        if (IsWindow(hWnd)) {
            RestoreWindow(hWnd, state);
        }
    }
}

// Only call once no window shows our icons any more.
void DestroyAllIcons() {
    for (auto& [name, cached] : g_iconCache) {
        DestroyIconPair(cached.icons);
    }
    g_iconCache.clear();

    for (auto& pair : g_retiredIcons) {
        DestroyIconPair(pair);
    }
    g_retiredIcons.clear();
}

void Reload() {
    // Put the original icons back before freeing ours, then start over.
    RestoreAllWindows();
    g_windows.clear();
    DestroyAllIcons();

    LoadSettings();
    QueueAllWindows();
}

// ---------------------------------------------------------------------------
// Worker thread and mod entry points

DWORD WINAPI WorkerThread(LPVOID) {
    MSG msg;
    // Create the message queue before the mod init continues.
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    SetEvent(g_readyEvent);

    LoadSettings();

    DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    HWINEVENTHOOK showHook =
        SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_SHOW, nullptr,
                        WinEventProc, 0, 0, flags);
    HWINEVENTHOOK nameHook =
        SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE,
                        nullptr, WinEventProc, 0, 0, flags);
    if (!showHook || !nameHook) {
        Wh_Log(L"SetWinEventHook failed");
    }

    QueueAllWindows();

    UINT_PTR recheckTimer = SetTimer(nullptr, 0, kRecheckMs, nullptr);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr) {
            if (msg.message == WM_TIMER && msg.wParam == recheckTimer) {
                QueueManagedWindows();
                continue;
            }
            if (msg.message == WM_APP_DRAIN) {
                DrainPending();
                continue;
            }
            if (msg.message == WM_APP_RELOAD) {
                Reload();
                continue;
            }
            if (msg.message == WM_APP_STOP) {
                break;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (recheckTimer) {
        KillTimer(nullptr, recheckTimer);
    }
    if (showHook) {
        UnhookWinEvent(showHook);
    }
    if (nameHook) {
        UnhookWinEvent(nameHook);
    }

    RestoreAllWindows();
    g_windows.clear();
    g_pending.clear();
    DestroyAllIcons();
    return 0;
}

BOOL Wh_ModInit() {
    Wh_Log(L">");

    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &input, nullptr) !=
        Gdiplus::Ok) {
        Wh_Log(L"GdiplusStartup failed");
        return FALSE;
    }

    g_readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, &g_threadId);
    if (!g_thread) {
        Wh_Log(L"CreateThread failed");
        CloseHandle(g_readyEvent);
        g_readyEvent = nullptr;
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return FALSE;
    }

    WaitForSingleObject(g_readyEvent, INFINITE);
    return TRUE;
}

void Wh_ModUninit() {
    Wh_Log(L">");

    if (g_thread) {
        PostThreadMessageW(g_threadId, WM_APP_STOP, 0, 0);
        WaitForSingleObject(g_thread, 10000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }

    if (g_readyEvent) {
        CloseHandle(g_readyEvent);
        g_readyEvent = nullptr;
    }

    Gdiplus::GdiplusShutdown(g_gdiplusToken);
}

void Wh_ModSettingsChanged() {
    Wh_Log(L">");
    PostThreadMessageW(g_threadId, WM_APP_RELOAD, 0, 0);
}
