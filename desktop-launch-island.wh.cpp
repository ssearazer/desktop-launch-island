// ==WindhawkMod==
// @id              desktop-launch-island
// @name            Desktop Launch Island
// @description     Анимированная панель запуска, которая появляется только на рабочем столе.
// @version         1.0.1
// @author          Codex
// @include         explorer.exe
// @compilerOptions -lgdiplus -ldwmapi -lshell32 -lole32 -lgdi32 -luser32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Desktop Launch Island

Нажмите **Win+D**, чтобы показать рабочий стол. Наведите курсор на капсулу
или нажмите на неё. Откройте приложение, ярлык, папку или файл щелчком по
плитке. Стрелки внизу переключают страницы.

В настройках Windhawk можно выбрать угол экрана и дополнить содержимое
рабочего стола своими элементами. Для каждого элемента укажите полный путь
к программе, ярлыку, файлу или папке. Например, %WINDIR%\System32\notepad.exe.
Поле названия можно оставить пустым. Если нужна панель только со своим
списком, отключите «Показывать значки рабочего стола».

По умолчанию панель находится в правом верхнем углу основного монитора.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- corner: topRight
  $name: Угол основного монитора
  $options:
  - topRight: Верхний правый
  - topLeft: Верхний левый
  - bottomRight: Нижний правый
  - bottomLeft: Нижний левый
- includeDesktop: true
  $name: Показывать значки рабочего стола
- expandOnHover: true
  $name: Раскрывать при наведении
- extraItems:
  - - path: ""
      $name: Путь
      $description: Полный путь к программе, ярлыку, файлу или папке. Можно использовать переменные среды, например %WINDIR%.
    - label: ""
      $name: Название
      $description: Оставьте пустым, чтобы использовать имя из Проводника.
  $name: Свои элементы
*/
// ==/WindhawkModSettings==

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Gdiplus;

constexpr wchar_t kWindowClass[] = L"Windhawk.DesktopLaunchIsland.1";
constexpr UINT_PTR kPoll = 1;
constexpr UINT_PTR kAnimate = 2;
constexpr UINT kDesktopChanged = WM_APP + 1;
constexpr float kShadow = 14;
constexpr float kCompactWidth = 174;
constexpr float kCompactHeight = 48;
constexpr float kPanelWidth = 324;
constexpr float kHeader = 52;
constexpr float kRowHeight = 65;
constexpr int kColumns = 3;
constexpr int kRows = 2;
constexpr int kPageSize = kColumns * kRows;

HANDLE gThread;
HANDLE gStop;
std::atomic_uint gSettingsRevision;

struct ShellMemory {
    void operator()(void* value) const { CoTaskMemFree(value); }
};
using Pidl = std::unique_ptr<ITEMIDLIST, ShellMemory>;

struct Item {
    Pidl id;
    std::wstring name;
    std::unique_ptr<Bitmap> icon;
    bool iconLoaded = false;
};

std::wstring ReadString(PCWSTR key, int index = 0) {
    PCWSTR value = Wh_GetStringSetting(key, index);
    if (!value) return {};
    std::wstring result(value);
    Wh_FreeStringSetting(value);
    return result;
}

std::wstring ShellName(PCIDLIST_ABSOLUTE id) {
    PWSTR name = nullptr;
    if (FAILED(SHGetNameFromIDList(id, SIGDN_NORMALDISPLAY, &name))) return {};
    std::unique_ptr<wchar_t, ShellMemory> owned(name);
    return name;
}

std::wstring ExpandPath(std::wstring value) {
    const auto start = value.find_first_not_of(L" \t\r\n");
    if (start == std::wstring::npos) return {};
    value = value.substr(start, value.find_last_not_of(L" \t\r\n") - start + 1);
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
        value = value.substr(1, value.size() - 2);
    }
    DWORD size = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (!size) return {};
    std::wstring expanded(size, L'\0');
    if (ExpandEnvironmentStringsW(value.c_str(), expanded.data(), size) != size) return {};
    expanded.resize(size - 1);
    return expanded;
}

bool IsDesktopWindow(HWND window) {
    if (!window) return false;
    HWND shell = GetShellWindow();
    if (!shell) return false;
    HWND root = GetAncestor(window, GA_ROOT);
    if (root == shell) return true;

    DWORD shellPid = 0, pid = 0;
    GetWindowThreadProcessId(shell, &shellPid);
    GetWindowThreadProcessId(root, &pid);
    if (pid != shellPid) return false;

    wchar_t name[64]{};
    GetClassNameW(root, name, ARRAYSIZE(name));
    return wcscmp(name, L"Progman") == 0 ||
           (wcscmp(name, L"WorkerW") == 0 &&
            FindWindowExW(root, nullptr, L"SHELLDLL_DefView", nullptr));
}

BOOL CALLBACK CheckDesktopWindow(HWND window, LPARAM widgetParam) {
    if (window == reinterpret_cast<HWND>(widgetParam) || !IsWindowVisible(window) ||
        IsIconic(window) || IsDesktopWindow(window)) return TRUE;

    LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    LONG_PTR exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (style & WS_CHILD) return TRUE;
    if (!(exStyle & WS_EX_APPWINDOW) && (exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))) {
        return TRUE;
    }

    // Ignore shell infrastructure and windows on other virtual desktops.
    wchar_t name[64]{};
    GetClassNameW(window, name, ARRAYSIZE(name));
    if (wcscmp(name, L"Shell_TrayWnd") == 0 ||
        wcscmp(name, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(name, L"WorkerW") == 0 || wcscmp(name, L"Progman") == 0) return TRUE;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return TRUE;

    RECT rect{};
    return !GetWindowRect(window, &rect) || IsRectEmpty(&rect) ||
           !MonitorFromRect(&rect, MONITOR_DEFAULTTONULL);
}

bool DesktopExposed(HWND widget) {
    HWND foreground = GetForegroundWindow();
    if (foreground && !IsDesktopWindow(foreground)) return false;

    return EnumWindows(CheckDesktopWindow, reinterpret_cast<LPARAM>(widget)) != FALSE;
}

void Rounded(Graphics& graphics, Brush& brush, RectF rect, float radius) {
    const float diameter = std::min({radius * 2, rect.Width, rect.Height});
    GraphicsPath path;
    path.AddArc(rect.X, rect.Y, diameter, diameter, 180, 90);
    path.AddArc(rect.GetRight() - diameter, rect.Y, diameter, diameter, 270, 90);
    path.AddArc(rect.GetRight() - diameter, rect.GetBottom() - diameter, diameter, diameter, 0, 90);
    path.AddArc(rect.X, rect.GetBottom() - diameter, diameter, diameter, 90, 90);
    path.CloseFigure();
    graphics.FillPath(&brush, &path);
}

void Text(Graphics& graphics, const std::wstring& value, RectF area, float size,
          Color color, bool bold = false, bool center = false) {
    Font font(L"Segoe UI", size, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    SolidBrush brush(color);
    StringFormat format;
    format.SetFormatFlags(StringFormatFlagsNoWrap);
    format.SetTrimming(StringTrimmingEllipsisCharacter);
    format.SetAlignment(center ? StringAlignmentCenter : StringAlignmentNear);
    format.SetLineAlignment(StringAlignmentCenter);
    graphics.DrawString(value.c_str(), -1, &font, area, &format, &brush);
}

class Island {
public:
    HWND window = nullptr;
    void Tick();
    void Paint();
    void Hide();
    void Reload();
    void Click(PointF point);
    void ChangePage(int direction);
    void SetPointer(PointF point);
    void Leave();
    void Animate();
    int Hit(PointF point) const;

    bool dirty = true;
    bool handlingMessage = false;
    float scale = 1;

private:
    std::vector<Item> items_;
    std::vector<std::pair<std::wstring, std::wstring>> extraItems_;
    unsigned settingsRevision_ = ~0u;
    bool autoDesktop_ = true;
    bool hoverEnabled_ = true;
    bool right_ = true;
    bool bottom_ = false;
    bool pinned_ = false;
    bool over_ = false;
    bool tracking_ = false;
    bool shown_ = false;
    size_t page_ = 0;
    int hot_ = 0;
    float openness_ = 0;
    float appearance_ = 0;
    ULONGLONG lastFrame_ = 0;
    ULONGLONG nextRefresh_ = 0;
    ULONGLONG suppressUntil_ = 0;
    ULONGLONG exposedSince_ = 0;
    std::wstring launchError_;

    bool Expanded() const { return pinned_ || (over_ && hoverEnabled_); }
    size_t Pages() const { return std::max<size_t>(1, (items_.size() + kPageSize - 1) / kPageSize); }
    int Rows() const { return items_.size() > kColumns ? kRows : 1; }
    float FooterY() const { return kShadow + kHeader + Rows() * kRowHeight + 4; }
    float PanelHeight() const { return FooterY() - kShadow + (Pages() > 1 ? 42 : 12); }
    float Eased() const { return openness_ * openness_ * (3 - 2 * openness_); }
    float Width() const { return std::lerp(kCompactWidth, kPanelWidth, Eased()); }
    float Height() const { return std::lerp(kCompactHeight, PanelHeight(), Eased()); }
    RectF Tile(int index) const {
        return RectF(kShadow + 12.0f + (index % kColumns) * 101.0f,
                     kShadow + kHeader + (index / kColumns) * kRowHeight, 98, 62);
    }
    RectF Arrow(bool next) const {
        return RectF(kShadow + (next ? 258 : 14), FooterY(), 52, 30);
    }
    void Add(Pidl id, std::wstring name);
    void Motion();
    void Draw(Graphics& graphics);
};

void Island::Add(Pidl id, std::wstring name) {
    if (!id) return;
    auto existing = std::find_if(items_.begin(), items_.end(), [&](const Item& item) {
        return ILIsEqual(item.id.get(), id.get());
    });
    if (existing != items_.end()) {
        if (!name.empty()) existing->name = std::move(name);
        return;
    }
    if (name.empty()) name = ShellName(id.get());
    if (!name.empty()) items_.push_back({std::move(id), std::move(name), {}, false});
}

void Island::Reload() {
    auto oldItems = std::move(items_);
    items_.clear();
    if (autoDesktop_) {
        IShellFolder* desktop = nullptr;
        if (SUCCEEDED(SHGetDesktopFolder(&desktop))) {
            IEnumIDList* list = nullptr;
            if (desktop->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &list) == S_OK && list) {
                PITEMID_CHILD child = nullptr;
                while (list->Next(1, &child, nullptr) == S_OK) Add(Pidl(child), {});
                list->Release();
            }
            desktop->Release();
        }
    }

    for (const auto& [path, label] : extraItems_) {
        PIDLIST_ABSOLUTE id = nullptr;
        if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &id, 0, nullptr))) {
            Add(Pidl(id), label);
        }
    }
    std::stable_sort(items_.begin(), items_.end(), [](const Item& left, const Item& right) {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
                               left.name.c_str(), -1, right.name.c_str(), -1,
                               nullptr, nullptr, 0) == CSTR_LESS_THAN;
    });

    bool changed = items_.size() != oldItems.size();
    for (size_t index = 0; index < items_.size(); ++index) {
        auto& item = items_[index];
        if (index < oldItems.size() && ILIsEqual(item.id.get(), oldItems[index].id.get())) {
            item.icon = std::move(oldItems[index].icon);
            item.iconLoaded = oldItems[index].iconLoaded;
            changed |= item.name != oldItems[index].name;
        } else {
            changed = true;
        }
    }
    page_ = std::min(page_, Pages() - 1);
    dirty = false;
    nextRefresh_ = GetTickCount64() + 10000;
    if (changed && shown_) Paint();
}

void Island::Hide() {
    if (!shown_) return;
    shown_ = pinned_ = over_ = tracking_ = false;
    hot_ = 0;
    openness_ = appearance_ = 0;
    lastFrame_ = 0;
    KillTimer(window, kAnimate);
    ShowWindow(window, SW_HIDE);
}

void Island::Tick() {
    const unsigned revision = gSettingsRevision.load();
    if (settingsRevision_ != revision) {
        settingsRevision_ = revision;
        const auto corner = ReadString(L"corner");
        right_ = corner != L"topLeft" && corner != L"bottomLeft";
        bottom_ = corner == L"bottomLeft" || corner == L"bottomRight";
        autoDesktop_ = Wh_GetIntSetting(L"includeDesktop") != 0;
        hoverEnabled_ = Wh_GetIntSetting(L"expandOnHover") != 0;
        extraItems_.clear();
        for (int index = 0; index < 256; ++index) {
            auto path = ExpandPath(ReadString(L"extraItems[%d].path", index));
            if (!path.empty()) {
                extraItems_.emplace_back(std::move(path), ReadString(L"extraItems[%d].label", index));
            }
        }
        dirty = true;
        if (shown_) Motion();
    }

    const auto now = GetTickCount64();
    if (now < suppressUntil_ || !DesktopExposed(window)) {
        exposedSince_ = 0;
        Hide();
        return;
    }
    if (!exposedSince_) exposedSince_ = now;
    if (dirty || now >= nextRefresh_) Reload();
    if (shown_ || now - exposedSince_ < 130 || !DesktopExposed(window)) return;
    shown_ = true;
    appearance_ = 0.08f;
    Paint();
    ShowWindow(window, SW_SHOWNOACTIVATE);
    Motion();
}

void Island::Motion() {
    if (!lastFrame_) lastFrame_ = GetTickCount64();
    SetTimer(window, kAnimate, 16, nullptr);
}

void Island::Animate() {
    if (!DesktopExposed(window)) {
        exposedSince_ = 0;
        Hide();
        return;
    }
    const auto now = GetTickCount64();
    const float step = static_cast<float>(std::clamp<ULONGLONG>(now - lastFrame_, 1, 40));
    lastFrame_ = now;
    const float target = Expanded() ? 1.0f : 0.0f;
    openness_ += (target - openness_) * (1 - std::exp(-step / 59.0f));
    appearance_ = std::min(1.0f, appearance_ + step / 175.0f);
    if (std::abs(target - openness_) < 0.012f) openness_ = target;
    if (openness_ == target && appearance_ >= 1) {
        KillTimer(window, kAnimate);
        lastFrame_ = 0;
    }
    Paint();
}

int Island::Hit(PointF point) const {
    const RectF surface(kShadow, kShadow, Width(), Height());
    if (!surface.Contains(point)) return 0;
    if (point.Y < kShadow + kCompactHeight || openness_ < 0.87f) return -1;
    const size_t first = page_ * kPageSize;
    for (int index = 0; index < kPageSize && first + index < items_.size(); ++index) {
        if (Tile(index).Contains(point)) return index + 1;
    }
    if (Pages() > 1) {
        if (page_ > 0 && Arrow(false).Contains(point)) return -2;
        if (page_ + 1 < Pages() && Arrow(true).Contains(point)) return -3;
    }
    return 0;
}

void Island::SetPointer(PointF point) {
    if (!tracking_) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        tracking_ = TrackMouseEvent(&track) != FALSE;
    }
    bool previous = Expanded();
    over_ = true;
    int hit = Hit(point);
    SetCursor(LoadCursorW(nullptr, hit ? IDC_HAND : IDC_ARROW));
    if (previous != Expanded()) Motion();
    if (hot_ != hit) {
        hot_ = hit;
        Paint();
    }
}

void Island::Leave() {
    tracking_ = over_ = false;
    hot_ = 0;
    Motion();
}

void Island::ChangePage(int direction) {
    const auto next = static_cast<ptrdiff_t>(page_) + direction;
    if (next < 0 || static_cast<size_t>(next) >= Pages()) return;
    page_ = static_cast<size_t>(next);
    Paint();
}

void Island::Click(PointF point) {
    if (!DesktopExposed(window)) {
        Hide();
        return;
    }

    int hit = Hit(point);
    if (hit == -1) {
        pinned_ = !pinned_;
        Motion();
    } else if (hit == -2 || hit == -3) {
        ChangePage(hit == -2 ? -1 : 1);
    } else if (hit > 0) {
        const auto index = page_ * kPageSize + hit - 1;
        // Clone before invoking the shell, which can pump this thread's window messages.
        Pidl id(ILCloneFull(items_[index].id.get()));
        if (!id) return;
        std::wstring name = items_[index].name;
        suppressUntil_ = GetTickCount64() + 600;
        Hide();
        SHELLEXECUTEINFOW launch{sizeof(launch)};
        launch.fMask = SEE_MASK_IDLIST | SEE_MASK_FLAG_NO_UI;
        launch.lpIDList = id.get();
        launch.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&launch)) {
            launchError_ = L"Не удалось открыть: " + name;
        } else {
            launchError_.clear();
        }
        dirty = true;
    }
}

void Island::Draw(Graphics& graphics) {
    const RectF surface(kShadow, kShadow, Width(), Height());
    const float radius = std::lerp(24.0f, 27.0f, Eased());
    for (int spread = 11; spread >= 1; --spread) {
        float pad = spread * 0.75f;
        SolidBrush shadow(Color(5 + (11 - spread) * 2, 0, 0, 0));
        Rounded(graphics, shadow, RectF(surface.X - pad, surface.Y - pad + 3,
                                       surface.Width + 2 * pad, surface.Height + 2 * pad), radius + pad);
    }
    LinearGradientBrush fill(surface, Color(255, 35, 38, 44), Color(255, 18, 20, 24), LinearGradientModeVertical);
    Rounded(graphics, fill, surface, radius);

    SolidBrush iconPlate(Color(255, 55, 60, 69));
    Rounded(graphics, iconPlate, RectF(kShadow + 9, kShadow + 9, 30, 30), 11);
    SolidBrush mark(Color(255, 158, 241, 208));
    for (int dot = 0; dot < 4; ++dot) {
        Rounded(graphics, mark, RectF(kShadow + 17.0f + (dot % 2) * 8.0f,
                                     kShadow + 17.0f + (dot / 2) * 8.0f, 5, 5), 1.4f);
    }

    Text(graphics, launchError_.empty() ? L"Рабочий стол" : (openness_ > 0.87f ? launchError_ : L"Ошибка запуска"),
         RectF(kShadow + 48, kShadow + 10, surface.Width - 79, 28),
         13.5f, Color(255, 245, 247, 249), true);
    SolidBrush dots(Color(255, 135, 142, 154));
    for (int dot = 0; dot < 3; ++dot) {
        graphics.FillEllipse(&dots, surface.GetRight() - 25 + dot * 5.0f, kShadow + 23, 2.3f, 2.3f);
    }

    if (openness_ < 0.20f) return;
    graphics.SetClip(RectF(kShadow + 6, kShadow + 47, surface.Width - 12, std::max(0.0f, surface.Height - 51)));
    const auto alpha = static_cast<BYTE>(std::clamp((openness_ - 0.20f) / 0.57f, 0.0f, 1.0f) * 255);
    if (items_.empty()) {
        Text(graphics, L"Здесь пока пусто", RectF(kShadow + 20, kShadow + 48, kPanelWidth - 40, 64),
             13, Color(alpha, 202, 208, 218), false, true);
        return;
    }

    const size_t first = page_ * kPageSize;
    for (int index = 0; index < kPageSize && first + index < items_.size(); ++index) {
        const auto tile = Tile(index);
        auto& item = items_[first + index];
        SolidBrush tileFill(Color(static_cast<BYTE>(alpha * (hot_ == index + 1 ? 0.15f : 0.065f)),
                                  217, 226, 246));
        Rounded(graphics, tileFill, tile, 12);
        if (!item.iconLoaded) {
            item.iconLoaded = true;
            SHFILEINFOW info{};
            if (SHGetFileInfoW(reinterpret_cast<PCWSTR>(item.id.get()), 0, &info, sizeof(info),
                               SHGFI_PIDL | SHGFI_ICON | SHGFI_LARGEICON) && info.hIcon) {
                item.icon.reset(Bitmap::FromHICON(info.hIcon));
                DestroyIcon(info.hIcon);
            }
        }
        const RectF iconRect(tile.X + (tile.Width - 27) / 2, tile.Y + 7, 27, 27);
        if (item.icon && item.icon->GetLastStatus() == Ok) {
            ColorMatrix matrix{{{1,0,0,0,0}, {0,1,0,0,0}, {0,0,1,0,0},
                                {0,0,0,alpha / 255.0f,0}, {0,0,0,0,1}}};
            ImageAttributes opacity;
            opacity.SetColorMatrix(&matrix);
            graphics.DrawImage(item.icon.get(), iconRect, 0, 0,
                               static_cast<float>(item.icon->GetWidth()), static_cast<float>(item.icon->GetHeight()),
                               UnitPixel, &opacity);
        } else {
            SolidBrush fallback(Color(alpha, 95, 136, 130));
            Rounded(graphics, fallback, iconRect, 7);
        }
        Text(graphics, item.name, RectF(tile.X + 4, tile.Y + 37, tile.Width - 8, 19),
             11.5f, Color(alpha, 238, 241, 247), false, true);
    }

    if (Pages() > 1) {
        Text(graphics, std::to_wstring(page_ + 1) + L" / " + std::to_wstring(Pages()),
             RectF(kShadow + 72, FooterY(), kPanelWidth - 144, 30),
             11, Color(alpha, 179, 187, 200), false, true);
        for (bool next : {false, true}) {
            const bool enabled = next ? page_ + 1 < Pages() : page_ > 0;
            const auto area = Arrow(next);
            if (enabled && hot_ == (next ? -3 : -2)) {
                SolidBrush hover(Color(static_cast<BYTE>(alpha / 8), 217, 226, 246));
                Rounded(graphics, hover, area, 9);
            }
            Text(graphics, next ? L"›" : L"‹", area, 23,
                 Color(enabled ? alpha : static_cast<BYTE>(alpha / 3), 226, 235, 244), false, true);
        }
    }
}

void Island::Paint() {
    if (!shown_) return;
    scale = std::max(96u, GetDpiForWindow(window)) / 96.0f;
    const int width = static_cast<int>(std::ceil((Width() + 2 * kShadow) * scale));
    const int height = static_cast<int>(std::ceil((Height() + 2 * kShadow) * scale));

    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor)) return;

    BITMAPINFO dib{};
    dib.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dib.bmiHeader.biWidth = width;
    dib.bmiHeader.biHeight = -height;
    dib.bmiHeader.biPlanes = 1;
    dib.bmiHeader.biBitCount = 32;
    dib.bmiHeader.biCompression = BI_RGB;

    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return;
    void* pixels = nullptr;
    HBITMAP image = CreateDIBSection(dc, &dib, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (image && pixels) {
        HGDIOBJ previous = SelectObject(dc, image);
        {
            Bitmap target(width, height, width * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(pixels));
            Graphics graphics(&target);
            graphics.Clear(Color(0, 0, 0, 0));
            graphics.ScaleTransform(scale, scale);
            graphics.SetSmoothingMode(SmoothingModeAntiAlias);
            graphics.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
            graphics.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            Draw(graphics);
        }

        const int edge = static_cast<int>(std::round(6 * scale));
        const int slide = static_cast<int>(std::round((1 - appearance_) * 9 * scale));
        POINT position{
            right_ ? monitor.rcWork.right - width - edge : monitor.rcWork.left + edge,
            bottom_ ? monitor.rcWork.bottom - height - edge + slide : monitor.rcWork.top + edge - slide
        };
        POINT origin{};
        SIZE size{width, height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, static_cast<BYTE>(appearance_ * 255), AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, &position, &size, dc, &origin, 0, &blend, ULW_ALPHA);
        SelectObject(dc, previous);
    }
    if (image) DeleteObject(image);
    DeleteDC(dc);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_NCCREATE) {
        auto* island = static_cast<Island*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(island));
        island->window = window;
    }
    auto* island = reinterpret_cast<Island*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!island) return DefWindowProcW(window, message, wp, lp);
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == kDesktopChanged) {
        island->dirty = true;
        return 0;
    }
    // A shell extension can pump messages during enumeration, icon lookup or launch.
    if (island->handlingMessage) return DefWindowProcW(window, message, wp, lp);
    struct DispatchGuard {
        bool& active;
        explicit DispatchGuard(bool& value) : active(value) { active = true; }
        ~DispatchGuard() { active = false; }
    } dispatch(island->handlingMessage);
    const auto mousePoint = [&] {
        return PointF(GET_X_LPARAM(lp) / island->scale, GET_Y_LPARAM(lp) / island->scale);
    };
    switch (message) {
    case WM_TIMER:
        if (wp == kPoll) island->Tick();
        if (wp == kAnimate) island->Animate();
        return 0;
    case WM_MOUSEMOVE:
        island->SetPointer(mousePoint());
        return 0;
    case WM_MOUSELEAVE:
        island->Leave();
        return 0;
    case WM_LBUTTONUP:
        island->Click(mousePoint());
        return 0;
    case WM_MOUSEWHEEL:
        island->ChangePage(GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1);
        return 0;
    case WM_DPICHANGED:
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        island->Paint();
        break;
    }
    return DefWindowProcW(window, message, wp, lp);
}

DWORD WINAPI RunIsland(void*) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 0;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ULONG_PTR gdiplus = 0;
    GdiplusStartupInput startup;
    if (GdiplusStartup(&gdiplus, &startup, nullptr) != Ok) {
        CoUninitialize();
        return 0;
    }

    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<PCWSTR>(&WindowProc), &module);
    WNDCLASSW type{};
    type.hInstance = module;
    type.lpszClassName = kWindowClass;
    type.lpfnWndProc = WindowProc;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (RegisterClassW(&type)) {
        Island island;
        HWND window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                                      kWindowClass, L"Desktop Launch Island", WS_POPUP,
                                      0, 0, 0, 0, nullptr, nullptr, module, &island);
        if (window) {
            PIDLIST_ABSOLUTE desktop = nullptr;
            ULONG notification = 0;
            if (SUCCEEDED(SHGetSpecialFolderLocation(nullptr, CSIDL_DESKTOP, &desktop))) {
                SHChangeNotifyEntry entry{desktop, FALSE};
                notification = SHChangeNotifyRegister(window, SHCNRF_ShellLevel | SHCNRF_InterruptLevel |
                                                               SHCNRF_NewDelivery,
                                                      SHCNE_DISKEVENTS | SHCNE_ASSOCCHANGED,
                                                      kDesktopChanged, 1, &entry);
                CoTaskMemFree(desktop);
            }
            SetTimer(window, kPoll, 110, nullptr);
            while (MsgWaitForMultipleObjects(1, &gStop, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
                MSG message{};
                while (WaitForSingleObject(gStop, 0) == WAIT_TIMEOUT &&
                       PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            if (notification) SHChangeNotifyDeregister(notification);
            DestroyWindow(window);
        }
        UnregisterClassW(kWindowClass, module);
    }

    GdiplusShutdown(gdiplus);
    CoUninitialize();
    return 0;
}
}  // namespace

BOOL Wh_ModInit() {
    DWORD shellPid = 0;
    HWND shell = GetShellWindow();
    if (!shell) shell = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (shell) GetWindowThreadProcessId(shell, &shellPid);
    if (shellPid && shellPid != GetCurrentProcessId()) return FALSE;

    gStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!gStop) return FALSE;
    gThread = CreateThread(nullptr, 0, RunIsland, nullptr, 0, nullptr);
    if (gThread) return TRUE;
    CloseHandle(gStop);
    gStop = nullptr;
    return FALSE;
}

void Wh_ModSettingsChanged() {
    ++gSettingsRevision;
}

void Wh_ModUninit() {
    SetEvent(gStop);
    WaitForSingleObject(gThread, INFINITE);
    CloseHandle(gThread);
    CloseHandle(gStop);
}
