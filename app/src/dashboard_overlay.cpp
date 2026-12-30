#include "dashboard_overlay.h"

#include <windows.h>
#include <objidl.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

// MinGW 下 gdiplus 头文件依赖 min/max
using std::max;
using std::min;
#include <gdiplus.h>

// OpenVR 纯 C 函数表头文件
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#pragma push_macro("__WIN32")
#undef __WIN32
#include "openvr_capi.h"
#pragma pop_macro("__WIN32")
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace scf::app {
namespace {

constexpr uint32_t kPanelWidth = 1024;
constexpr uint32_t kPanelHeight = 640;
constexpr uint32_t kThumbSize = 256;
constexpr float kPanelWidthMeters = 2.25f;

constexpr char kOverlayKey[] = "local.steamvr.controllerfreeze.dashboard";
constexpr char kOverlayFriendlyName[] = "控制器冻结";
constexpr uint64_t kToastDurationMs = 3200;
constexpr uint64_t kHoverRedrawThrottleMs = 33;  // 纯悬停重绘节流上限（约 30Hz）

// -----------------------------------------------------------------------------
// 调色板常量：极夜石板（Slate Obsidian）× 冰川极光（Glacier Cyan）原创视觉系统
// -----------------------------------------------------------------------------
namespace palette {
const Gdiplus::Color kBgTop(255, 11, 15, 23);           // #0B0F17
const Gdiplus::Color kBgBottom(255, 15, 23, 38);        // #0F1726
const Gdiplus::Color kPanelSurface(255, 18, 26, 41);    // #121A29
const Gdiplus::Color kCardSurface(255, 23, 33, 51);     // #172133
const Gdiplus::Color kCardSurfaceAlt(255, 20, 29, 46);  // #141D2E
const Gdiplus::Color kWellSurface(255, 10, 15, 26);     // #0A0F1A
const Gdiplus::Color kFooterSurface(255, 14, 21, 35);   // #0E1523

const Gdiplus::Color kBorderSubtle(26, 226, 232, 240);
const Gdiplus::Color kBorderSoft(46, 148, 163, 184);
const Gdiplus::Color kBorderCyan(150, 56, 189, 248);
const Gdiplus::Color kBorderHover(245, 125, 211, 252);

const Gdiplus::Color kTextPrimary(255, 248, 250, 252);    // #F8FAFC
const Gdiplus::Color kTextSecondary(255, 203, 213, 225);  // #CBD5E1
const Gdiplus::Color kTextMuted(255, 139, 155, 180);      // #8B9BB4
const Gdiplus::Color kTextDim(255, 96, 114, 142);         // #60728E

const Gdiplus::Color kCyan(255, 34, 211, 238);        // #22D3EE
const Gdiplus::Color kCyanDeep(255, 14, 165, 233);    // #0EA5E9
const Gdiplus::Color kIndigo(255, 79, 70, 229);       // #4F46E5
const Gdiplus::Color kEmerald(255, 16, 185, 129);     // #10B981
const Gdiplus::Color kAmber(255, 245, 158, 11);       // #F59E0B
const Gdiplus::Color kRose(255, 244, 63, 94);         // #F43F5E
const Gdiplus::Color kViolet(255, 139, 92, 246);      // #8B5CF6
}  // namespace palette

uint64_t Fnv1aMix(uint64_t hash, uint64_t value) noexcept {
    hash ^= value;
    hash *= 1099511628211ull;
    return hash;
}

Gdiplus::Color ShiftBrightness(const Gdiplus::Color& c, int delta) {
    const auto clampByte = [](int v) -> BYTE {
        return static_cast<BYTE>(std::clamp(v, 0, 255));
    };
    return Gdiplus::Color(
        c.GetA(),
        clampByte(static_cast<int>(c.GetR()) + delta),
        clampByte(static_cast<int>(c.GetG()) + delta),
        clampByte(static_cast<int>(c.GetB()) + delta));
}

void AddRoundedRectPath(Gdiplus::GraphicsPath& path,
                        float x,
                        float y,
                        float w,
                        float h,
                        float radius) {
    const float r = std::max(0.5f, std::min(radius, std::min(w, h) * 0.5f));
    const float d = r * 2.0f;
    path.Reset();
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRoundedRect(Gdiplus::Graphics& g,
                     float x,
                     float y,
                     float w,
                     float h,
                     float radius,
                     const Gdiplus::Color& fillColor) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectPath(path, x, y, w, h, radius);
    Gdiplus::SolidBrush brush(fillColor);
    g.FillPath(&brush, &path);
}

void FillRoundedRectGradient(Gdiplus::Graphics& g,
                             float x,
                             float y,
                             float w,
                             float h,
                             float radius,
                             const Gdiplus::Color& c1,
                             const Gdiplus::Color& c2,
                             bool diagonal = true) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectPath(path, x, y, w, h, radius);
    const Gdiplus::PointF p1(x, y);
    const Gdiplus::PointF p2(diagonal ? (x + w) : x, y + h);
    Gdiplus::LinearGradientBrush brush(p1, p2, c1, c2);
    g.FillPath(&brush, &path);
}

void StrokeRoundedRect(Gdiplus::Graphics& g,
                       float x,
                       float y,
                       float w,
                       float h,
                       float radius,
                       const Gdiplus::Color& strokeColor,
                       float thickness) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectPath(path, x, y, w, h, radius);
    Gdiplus::Pen pen(strokeColor, thickness);
    g.DrawPath(&pen, &path);
}

void DrawRadialGlow(Gdiplus::Graphics& g,
                    float cx,
                    float cy,
                    float rx,
                    float ry,
                    const Gdiplus::Color& centerColor) {
    Gdiplus::GraphicsPath path;
    path.AddEllipse(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
    Gdiplus::PathGradientBrush pgb(&path);
    pgb.SetCenterColor(centerColor);
    Gdiplus::Color surroundColor(0, centerColor.GetR(), centerColor.GetG(), centerColor.GetB());
    INT count = 1;
    pgb.SetSurroundColors(&surroundColor, &count);
    g.FillPath(&pgb, &path);
}

// 原创「冰晶菱形 + 精密准星锁定核」品牌徽标（与 Cymple 风格彻底区隔）
void DrawFreezeLogo(Gdiplus::Graphics& g,
                         float cx,
                         float cy,
                         float radius,
                         const Gdiplus::Color& primary,
                         const Gdiplus::Color& accent,
                         float strokeWidth) {
    // 外菱形锁框
    Gdiplus::PointF outerDiamond[4] = {
        {cx, cy - radius},
        {cx + radius, cy},
        {cx, cy + radius},
        {cx - radius, cy},
    };
    Gdiplus::Pen outerPen(primary, strokeWidth);
    outerPen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawPolygon(&outerPen, outerDiamond, 4);

    // 四向精密准星短刻线（向内指向锁定核）
    Gdiplus::Pen tickPen(accent, std::max(1.5f, strokeWidth * 0.85f));
    tickPen.SetStartCap(Gdiplus::LineCapRound);
    tickPen.SetEndCap(Gdiplus::LineCapRound);
    const float rIn = radius * 0.42f;
    const float rOut = radius * 0.78f;
    g.DrawLine(&tickPen, cx, cy - rOut, cx, cy - rIn);
    g.DrawLine(&tickPen, cx, cy + rOut, cx, cy + rIn);
    g.DrawLine(&tickPen, cx - rOut, cy, cx - rIn, cy);
    g.DrawLine(&tickPen, cx + rOut, cy, cx + rIn, cy);

    // 四角斜向极微冰晶折点
    const float diag = radius * 0.44f;
    const float diagIn = radius * 0.24f;
    Gdiplus::Pen diagPen(Gdiplus::Color(175, primary.GetR(), primary.GetG(), primary.GetB()),
                         std::max(1.2f, strokeWidth * 0.6f));
    diagPen.SetStartCap(Gdiplus::LineCapRound);
    diagPen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawLine(&diagPen, cx - diag, cy - diag, cx - diagIn, cy - diagIn);
    g.DrawLine(&diagPen, cx + diag, cy - diag, cx + diagIn, cy - diagIn);
    g.DrawLine(&diagPen, cx - diag, cy + diag, cx - diagIn, cy + diagIn);
    g.DrawLine(&diagPen, cx + diag, cy + diag, cx + diagIn, cy + diagIn);

    // 中心锁定菱形核
    const float coreR = radius * 0.23f;
    Gdiplus::PointF coreDiamond[4] = {
        {cx, cy - coreR},
        {cx + coreR, cy},
        {cx, cy + coreR},
        {cx - coreR, cy},
    };
    Gdiplus::SolidBrush coreBrush(accent);
    g.FillPolygon(&coreBrush, coreDiamond, 4);
}

// 绘制小图标：时钟/定时（主按钮用）
void DrawTimerIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& color) {
    Gdiplus::Pen pen(color, 2.2f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawEllipse(&pen, cx - r, cy - r, r * 2.0f, r * 2.0f);
    // 顶部表冠
    g.DrawLine(&pen, cx - r * 0.35f, cy - r - 3.5f, cx + r * 0.35f, cy - r - 3.5f);
    // 指针
    g.DrawLine(&pen, cx, cy, cx, cy - r * 0.52f);
    g.DrawLine(&pen, cx, cy, cx + r * 0.44f, cy + r * 0.22f);
}

// 绘制小图标：定格锚点/锁（立即冻结用）
void DrawAnchorLockIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& color) {
    Gdiplus::Pen pen(color, 2.2f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    // 外圆环 + 十字准星
    g.DrawEllipse(&pen, cx - r * 0.72f, cy - r * 0.72f, r * 1.44f, r * 1.44f);
    g.DrawLine(&pen, cx, cy - r, cx, cy - r * 0.45f);
    g.DrawLine(&pen, cx, cy + r * 0.45f, cx, cy + r);
    g.DrawLine(&pen, cx - r, cy, cx - r * 0.45f, cy);
    g.DrawLine(&pen, cx + r * 0.45f, cy, cx + r, cy);
    Gdiplus::SolidBrush dot(color);
    g.FillEllipse(&dot, cx - 2.6f, cy - 2.6f, 5.2f, 5.2f);
}

// 绘制小图标：解锁/释放（全部解冻用）
void DrawUnlockIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& color) {
    Gdiplus::Pen pen(color, 2.2f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    // 锁体
    StrokeRoundedRect(g, cx - r * 0.65f, cy - r * 0.1f, r * 1.3f, r * 0.95f, 3.5f, color, 2.1f);
    // 打开的锁梁
    g.DrawArc(&pen, cx - r * 0.42f, cy - r * 0.92f, r * 0.84f, r * 0.92f, 185.0f, 140.0f);
    Gdiplus::SolidBrush dot(color);
    g.FillEllipse(&dot, cx - 2.2f, cy + r * 0.28f, 4.4f, 4.4f);
}

// 绘制小图标：摇杆（策略侧栏用）
void DrawJoystickIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& color, bool locked) {
    Gdiplus::Pen pen(color, 2.0f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    // 底座椭圆
    g.DrawEllipse(&pen, cx - r * 0.78f, cy + r * 0.18f, r * 1.56f, r * 0.62f);
    // 杆身
    g.DrawLine(&pen, cx, cy + r * 0.35f, cx, cy - r * 0.32f);
    // 摇杆帽
    Gdiplus::SolidBrush cap(color);
    g.FillEllipse(&cap, cx - r * 0.34f, cy - r * 0.88f, r * 0.68f, r * 0.68f);
    if (locked) {
        // 锁定斜杠提示
        Gdiplus::Pen slashPen(palette::kCyan, 2.0f);
        slashPen.SetStartCap(Gdiplus::LineCapRound);
        slashPen.SetEndCap(Gdiplus::LineCapRound);
        g.DrawLine(&slashPen, cx - r * 0.75f, cy - r * 0.72f, cx + r * 0.75f, cy + r * 0.72f);
    }
}

// 绘制小图标：菜单射线（菜单自动解冻用）
void DrawDashboardRayIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& color) {
    StrokeRoundedRect(g, cx - r * 0.82f, cy - r * 0.68f, r * 1.64f, r * 1.12f, 3.0f, color, 2.0f);
    Gdiplus::Pen pen(color, 1.9f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    // 底部支架
    g.DrawLine(&pen, cx - r * 0.36f, cy + r * 0.74f, cx + r * 0.36f, cy + r * 0.74f);
    // 射线斜线
    g.DrawLine(&pen, cx - r * 0.45f, cy + r * 0.15f, cx + r * 0.35f, cy - r * 0.28f);
    Gdiplus::SolidBrush dot(color);
    g.FillEllipse(&dot, cx + r * 0.22f, cy - r * 0.40f, 4.5f, 4.5f);
}

// 绘制现代药丸开关（Pill Toggle）
void DrawPillSwitch(Gdiplus::Graphics& g, float x, float y, float w, float h, bool enabled, bool hovered) {
    const float radius = h * 0.5f;
    if (enabled) {
        FillRoundedRectGradient(
            g, x, y, w, h, radius,
            hovered ? Gdiplus::Color(255, 56, 224, 248) : palette::kCyan,
            hovered ? Gdiplus::Color(255, 37, 179, 242) : palette::kCyanDeep,
            true);
    } else {
        FillRoundedRect(
            g, x, y, w, h, radius,
            hovered ? Gdiplus::Color(255, 45, 59, 82) : Gdiplus::Color(255, 32, 43, 64));
        StrokeRoundedRect(g, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, radius, Gdiplus::Color(90, 148, 163, 184), 1.0f);
    }

    const float pad = 3.5f;
    const float knobD = h - pad * 2.0f;
    const float knobX = enabled ? (x + w - pad - knobD) : (x + pad);
    const float knobY = y + pad;
    Gdiplus::SolidBrush knobBrush(enabled ? palette::kTextPrimary : Gdiplus::Color(255, 168, 182, 204));
    g.FillEllipse(&knobBrush, knobX, knobY, knobD, knobD);
}

// 将 GDI+ 32bppARGB 位图转换为 RGBA8（Top-Left 原点）
bool CopyBitmapToRgba(Gdiplus::Bitmap& bmp, uint32_t width, uint32_t height, std::vector<uint8_t>& outRgba) {
    Gdiplus::Rect lockRect(0, 0, static_cast<INT>(width), static_cast<INT>(height));
    Gdiplus::BitmapData data{};
    if (bmp.LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        return false;
    }

    outRgba.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u);
    const auto* srcBase = static_cast<const uint8_t*>(data.Scan0);
    const int stride = data.Stride;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* srcRow = srcBase + static_cast<std::ptrdiff_t>(y) * stride;
        uint8_t* dstRow = outRgba.data() + static_cast<std::size_t>(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            // 小端 32bppARGB 在内存中按 B, G, R, A 顺序存放
            dstRow[x * 4 + 0] = srcRow[x * 4 + 2];  // R
            dstRow[x * 4 + 1] = srcRow[x * 4 + 1];  // G
            dstRow[x * 4 + 2] = srcRow[x * 4 + 0];  // B
            dstRow[x * 4 + 3] = srcRow[x * 4 + 3];  // A
        }
    }

    bmp.UnlockBits(&data);
    return true;
}

std::wstring TargetHandLabel(scf::ipc::TargetHand target) {
    switch (target) {
        case scf::ipc::TargetHand::Left:
            return L"左手";
        case scf::ipc::TargetHand::Right:
            return L"右手";
        default:
            return L"双手";
    }
}

struct HandViewInfo {
    bool connected = false;
    scf::ipc::FreezeMode mode = scf::ipc::FreezeMode::Running;
    uint32_t countdownRemainingMs = 0;
    bool joystickLocked = false;
    uint8_t joystickAxisCount = 0;
    std::wstring serialTail;
};

void ExtractHandViews(const DashboardRenderState& state,
                      HandViewInfo& leftOut,
                      HandViewInfo& rightOut,
                      bool& anyFrozenOrBypass,
                      bool& anyCountdown,
                      uint32_t& minCountdownMs) {
    leftOut = {};
    rightOut = {};
    anyFrozenOrBypass = false;
    anyCountdown = false;
    minCountdownMs = 0;

    if (!state.ipcConnected) {
        return;
    }

    const auto& resp = state.driverStatus;
    const uint32_t count = std::min<uint32_t>(resp.controllerCount, scf::ipc::kMaxTrackedControllers);

    auto fillHand = [](HandViewInfo& dst, const scf::ipc::ControllerStatusInfo& src) {
        dst.connected = true;
        dst.mode = src.mode;
        dst.countdownRemainingMs = (src.mode == scf::ipc::FreezeMode::Countdown) ? src.countdownRemainingMs : 0u;
        dst.joystickLocked = (src.joystickLocked != 0);
        dst.joystickAxisCount = src.joystickAxisCount;

        // 提取序列号尾部用于区分识别（纯 ASCII 安全转换）
        const std::size_t len = strnlen(src.serial, scf::ipc::kMaxSerialLength);
        if (len > 0) {
            const std::size_t take = std::min<std::size_t>(len, 10);
            dst.serialTail.clear();
            for (std::size_t i = len - take; i < len; ++i) {
                const unsigned char ch = static_cast<unsigned char>(src.serial[i]);
                if (ch >= 32 && ch < 127) {
                    dst.serialTail.push_back(static_cast<wchar_t>(ch));
                }
            }
        }
    };

    for (uint32_t i = 0; i < count; ++i) {
        const auto& c = resp.controllers[i];
        if (c.role == scf::ipc::ControllerRole::Left && !leftOut.connected) {
            fillHand(leftOut, c);
        } else if (c.role == scf::ipc::ControllerRole::Right && !rightOut.connected) {
            fillHand(rightOut, c);
        }

        if (c.mode == scf::ipc::FreezeMode::Frozen || c.mode == scf::ipc::FreezeMode::DashboardBypass) {
            anyFrozenOrBypass = true;
        } else if (c.mode == scf::ipc::FreezeMode::Countdown) {
            if (!anyCountdown || c.countdownRemainingMs < minCountdownMs) {
                minCountdownMs = c.countdownRemainingMs;
            }
            anyCountdown = true;
        }
    }
}

void GetHandModeVisual(const HandViewInfo& hand,
                       bool ipcConnected,
                       std::wstring& statusText,
                       Gdiplus::Color& accentColor) {
    if (!ipcConnected || !hand.connected) {
        statusText = ipcConnected ? L"等待连接" : L"驱动离线";
        accentColor = palette::kTextDim;
        return;
    }
    switch (hand.mode) {
        case scf::ipc::FreezeMode::Running:
            statusText = L"实时追踪中";
            accentColor = palette::kEmerald;
            break;
        case scf::ipc::FreezeMode::Countdown: {
            wchar_t buf[32] = {};
            swprintf(buf, std::size(buf), L"倒计时 %.1fs", static_cast<double>(hand.countdownRemainingMs) / 1000.0);
            statusText = buf;
            accentColor = palette::kAmber;
            break;
        }
        case scf::ipc::FreezeMode::Frozen:
            statusText = L"位姿已冻结";
            accentColor = palette::kCyan;
            break;
        case scf::ipc::FreezeMode::DashboardBypass:
            statusText = L"冻结 · 菜单放行";
            accentColor = palette::kViolet;
            break;
        default:
            statusText = L"状态未知";
            accentColor = palette::kTextMuted;
            break;
    }
}

}  // namespace

DashboardOverlay::DashboardOverlay() {
    BuildHitRegions();
}

DashboardOverlay::~DashboardOverlay() {
    Shutdown();
}

void DashboardOverlay::BuildHitRegions() {
    hitRegions_.clear();

    // 左栏：左右手实时状态卡（点击可快捷切换对应目标手）
    hitRegions_.push_back({ControlId::HandCardLeft, {28.0f, 102.0f, 294.0f, 118.0f}});
    hitRegions_.push_back({ControlId::HandCardRight, {338.0f, 102.0f, 294.0f, 118.0f}});

    // 左栏控制台：目标手分段条（双手 / 左手 / 右手）
    hitRegions_.push_back({ControlId::TargetBoth, {52.0f, 282.0f, 80.0f, 38.0f}});
    hitRegions_.push_back({ControlId::TargetLeft, {136.0f, 282.0f, 80.0f, 38.0f}});
    hitRegions_.push_back({ControlId::TargetRight, {220.0f, 282.0f, 80.0f, 38.0f}});

    // 左栏控制台：倒计时分段条（3s / 5s / 10s / 30s）
    hitRegions_.push_back({ControlId::Preset3s, {328.0f, 282.0f, 67.0f, 38.0f}});
    hitRegions_.push_back({ControlId::Preset5s, {399.0f, 282.0f, 67.0f, 38.0f}});
    hitRegions_.push_back({ControlId::Preset10s, {470.0f, 282.0f, 67.0f, 38.0f}});
    hitRegions_.push_back({ControlId::Preset30s, {541.0f, 282.0f, 67.0f, 38.0f}});

    // 左栏控制台：核心操作按钮组
    hitRegions_.push_back({ControlId::CardCountdown, {48.0f, 346.0f, 322.0f, 198.0f}});
    hitRegions_.push_back({ControlId::CardFreezeNow, {384.0f, 346.0f, 228.0f, 92.0f}});
    hitRegions_.push_back({ControlId::CardUnfreezeAll, {384.0f, 452.0f, 228.0f, 92.0f}});

    // 右栏：防漂移与交互策略三张独立开关卡
    hitRegions_.push_back({ControlId::RowLockJoystickAlways, {668.0f, 174.0f, 312.0f, 114.0f}});
    hitRegions_.push_back({ControlId::ToggleLockJoystickWhenFrozen, {668.0f, 302.0f, 312.0f, 114.0f}});
    hitRegions_.push_back({ControlId::ToggleDashboardBypass, {668.0f, 430.0f, 312.0f, 114.0f}});
}

DashboardOverlay::ControlId DashboardOverlay::HitTest(float x, float y) const noexcept {
    for (const auto& r : hitRegions_) {
        if (r.rect.Contains(x, y)) {
            return r.id;
        }
    }
    return ControlId::None;
}

bool DashboardOverlay::InitD3D11() {
    ShutdownD3D11();

    static constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    D3D_FEATURE_LEVEL createdLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        kFeatureLevels,
        static_cast<UINT>(std::size(kFeatureLevels)),
        D3D11_SDK_VERSION,
        &d3dDevice_,
        &createdLevel,
        &d3dContext_);

    if (FAILED(hr) || !d3dDevice_ || !d3dContext_) {
        ShutdownD3D11();
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            0,
            kFeatureLevels,
            static_cast<UINT>(std::size(kFeatureLevels)),
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &createdLevel,
            &d3dContext_);
        if (FAILED(hr) || !d3dDevice_ || !d3dContext_) {
            ShutdownD3D11();
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC panelDesc{};
    panelDesc.Width = kPanelWidth;
    panelDesc.Height = kPanelHeight;
    panelDesc.MipLevels = 1;
    panelDesc.ArraySize = 1;
    panelDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    panelDesc.SampleDesc.Count = 1;
    panelDesc.SampleDesc.Quality = 0;
    panelDesc.Usage = D3D11_USAGE_DEFAULT;
    panelDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    panelDesc.CPUAccessFlags = 0;
    panelDesc.MiscFlags = 0;

    for (int i = 0; i < 2; ++i) {
        hr = d3dDevice_->CreateTexture2D(&panelDesc, nullptr, &panelTextures_[i]);
        if (FAILED(hr) || !panelTextures_[i]) {
            ShutdownD3D11();
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC thumbDesc = panelDesc;
    thumbDesc.Width = kThumbSize;
    thumbDesc.Height = kThumbSize;
    hr = d3dDevice_->CreateTexture2D(&thumbDesc, nullptr, &thumbTexture_);
    if (FAILED(hr) || !thumbTexture_) {
        // 缩略图纹理失败不影响主面板双缓冲
        if (thumbTexture_) {
            thumbTexture_->Release();
            thumbTexture_ = nullptr;
        }
    }

    panelTexIndex_ = 0;
    d3dReady_ = true;
    return true;
}

void DashboardOverlay::ShutdownD3D11() {
    if (thumbTexture_) {
        thumbTexture_->Release();
        thumbTexture_ = nullptr;
    }
    for (int i = 0; i < 2; ++i) {
        if (panelTextures_[i]) {
            panelTextures_[i]->Release();
            panelTextures_[i] = nullptr;
        }
    }
    if (d3dContext_) {
        d3dContext_->Flush();
        d3dContext_->Release();
        d3dContext_ = nullptr;
    }
    if (d3dDevice_) {
        d3dDevice_->Release();
        d3dDevice_ = nullptr;
    }
    panelTexIndex_ = 0;
    d3dReady_ = false;
}

bool DashboardOverlay::Initialize(void* overlayFnTable) {
    Shutdown();

    if (!overlayFnTable) {
        return false;
    }

    auto* fn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable);
    if (!fn->CreateDashboardOverlay || !fn->SetOverlayRaw || !fn->SetOverlayInputMethod ||
        !fn->SetOverlayMouseScale || !fn->SetOverlayWidthInMeters || !fn->PollNextOverlayEvent) {
        return false;
    }

    Gdiplus::GdiplusStartupInput startupInput{};
    ULONG_PTR token = 0;
    if (Gdiplus::GdiplusStartup(&token, &startupInput, nullptr) != Gdiplus::Ok) {
        return false;
    }
    gdiplusToken_ = static_cast<unsigned long long>(token);
    gdiplusStarted_ = true;

    VROverlayHandle_t mainHandle = 0;
    VROverlayHandle_t thumbHandle = 0;
    const EVROverlayError err = fn->CreateDashboardOverlay(
        const_cast<char*>(kOverlayKey),
        const_cast<char*>(kOverlayFriendlyName),
        &mainHandle,
        &thumbHandle);
    if (err != EVROverlayError_VROverlayError_None || mainHandle == 0) {
        Shutdown();
        return false;
    }

    overlayFnTable_ = overlayFnTable;
    mainHandle_ = mainHandle;
    thumbHandle_ = thumbHandle;

    fn->SetOverlayWidthInMeters(mainHandle_, kPanelWidthMeters);
    fn->SetOverlayInputMethod(mainHandle_, VROverlayInputMethod_Mouse);

    HmdVector2_t mouseScale{};
    mouseScale.v[0] = static_cast<float>(kPanelWidth);
    mouseScale.v[1] = static_cast<float>(kPanelHeight);
    fn->SetOverlayMouseScale(mainHandle_, &mouseScale);

    // 初始化 Direct3D 11 持久双缓冲纹理；若失败将优雅回退至 SetOverlayRaw
    if (fn->SetOverlayTexture && InitD3D11()) {
        if (fn->SetOverlayTextureBounds) {
            VRTextureBounds_t bounds{0.0f, 0.0f, 1.0f, 1.0f};
            fn->SetOverlayTextureBounds(mainHandle_, &bounds);
            if (thumbHandle_ != 0 && thumbTexture_) {
                fn->SetOverlayTextureBounds(thumbHandle_, &bounds);
            }
        }
    }

    // 上传底栏缩略图与首帧面板画面
    UploadThumbnailIcon();

    DashboardRenderState initialState{};
    initialState.settings = LoadSettings();
    const uint64_t nowMs = GetTickCount64();
    if (RenderAndUploadPanel(initialState, nowMs)) {
        const uint64_t coreHash = ComputeCoreVisualHash(initialState, nowMs);
        lastCoreVisualHash_ = coreHash;
        lastFullVisualHash_ = Fnv1aMix(coreHash, static_cast<uint64_t>(hoverId_));
        lastRenderTickMs_ = nowMs;
    }

    wasVisible_ = false;
    forceRedraw_ = true;
    return true;
}

void DashboardOverlay::Shutdown() {
    if (overlayFnTable_) {
        auto* fn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable_);
        if (fn->ClearOverlayTexture) {
            if (mainHandle_ != 0) {
                fn->ClearOverlayTexture(mainHandle_);
            }
            if (thumbHandle_ != 0) {
                fn->ClearOverlayTexture(thumbHandle_);
            }
        }
        if (fn->DestroyOverlay) {
            if (mainHandle_ != 0) {
                fn->DestroyOverlay(mainHandle_);
            }
            if (thumbHandle_ != 0) {
                fn->DestroyOverlay(thumbHandle_);
            }
        }
    }

    // 在 OpenVR 销毁 Overlay 之后再释放 D3D11 资源，避免悬空纹理引用
    ShutdownD3D11();

    overlayFnTable_ = nullptr;
    mainHandle_ = 0;
    thumbHandle_ = 0;
    hoverId_ = ControlId::None;
    pressedId_ = ControlId::None;
    wasVisible_ = false;
    lastCoreVisualHash_ = 0;
    lastFullVisualHash_ = 0;
    lastRenderTickMs_ = 0;
    forceRedraw_ = true;

    if (gdiplusStarted_) {
        Gdiplus::GdiplusShutdown(static_cast<ULONG_PTR>(gdiplusToken_));
        gdiplusToken_ = 0;
        gdiplusStarted_ = false;
    }
}

bool DashboardOverlay::IsPanelVisible() const {
    if (!overlayFnTable_ || mainHandle_ == 0) {
        return false;
    }
    auto* fn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable_);
    if (!fn->IsOverlayVisible) {
        return false;
    }
    return fn->IsOverlayVisible(mainHandle_);
}

bool DashboardOverlay::UploadThumbnailIcon() {
    if (!overlayFnTable_ || thumbHandle_ == 0 || !gdiplusStarted_) {
        return false;
    }

    Gdiplus::Bitmap bmp(static_cast<INT>(kThumbSize), static_cast<INT>(kThumbSize), PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

    g.Clear(Gdiplus::Color(0, 0, 0, 0));

    // 原创极夜碳墨圆角底卡 + 顶部冰川极光晕染 + 霓虹微光边框
    FillRoundedRectGradient(
        g, 12.0f, 12.0f, 232.0f, 232.0f, 46.0f,
        Gdiplus::Color(255, 16, 25, 42),
        Gdiplus::Color(255, 9, 13, 22),
        true);

    // 限制极光晕染在圆角底卡内部
    {
        Gdiplus::GraphicsState saved = g.Save();
        Gdiplus::GraphicsPath clipPath;
        AddRoundedRectPath(clipPath, 12.0f, 12.0f, 232.0f, 232.0f, 46.0f);
        g.SetClip(&clipPath);
        DrawRadialGlow(g, 128.0f, 70.0f, 126.0f, 92.0f, Gdiplus::Color(92, 34, 211, 238));
        DrawRadialGlow(g, 200.0f, 210.0f, 96.0f, 84.0f, Gdiplus::Color(60, 79, 70, 229));
        g.Restore(saved);
    }

    // 双层微光边框
    StrokeRoundedRect(g, 14.0f, 14.0f, 228.0f, 228.0f, 44.0f, Gdiplus::Color(210, 34, 211, 238), 4.0f);
    StrokeRoundedRect(g, 21.0f, 21.0f, 214.0f, 214.0f, 38.0f, Gdiplus::Color(55, 226, 232, 240), 1.5f);

    // 居中原创菱形准星冰晶徽标
    DrawFreezeLogo(
        g, 128.0f, 102.0f, 54.0f,
        Gdiplus::Color(255, 56, 218, 248),
        Gdiplus::Color(255, 224, 248, 255),
        8.5f);

    // 底部高对比度标识
    Gdiplus::FontFamily family(L"Microsoft YaHei UI");
    Gdiplus::Font font(&family, 34.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    Gdiplus::SolidBrush textBrush(palette::kTextPrimary);
    g.DrawString(L"冻结", -1, &font, Gdiplus::RectF(16.0f, 172.0f, 224.0f, 52.0f), &fmt, &textBrush);

    std::vector<uint8_t> rgba;
    if (!CopyBitmapToRgba(bmp, kThumbSize, kThumbSize, rgba)) {
        return false;
    }

    auto* fn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable_);
    if (d3dReady_ && d3dContext_ && thumbTexture_ && fn->SetOverlayTexture) {
        d3dContext_->UpdateSubresource(thumbTexture_, 0, nullptr, rgba.data(), kThumbSize * 4u, 0);
        d3dContext_->Flush();
        Texture_t vrTex{};
        vrTex.handle = static_cast<void*>(thumbTexture_);
        vrTex.eType = ETextureType_TextureType_DirectX;
        vrTex.eColorSpace = EColorSpace_ColorSpace_Auto;
        const EVROverlayError err = fn->SetOverlayTexture(thumbHandle_, &vrTex);
        d3dContext_->Flush();
        if (err == EVROverlayError_VROverlayError_None) {
            return true;
        }
    }

    const EVROverlayError err = fn->SetOverlayRaw(thumbHandle_, rgba.data(), kThumbSize, kThumbSize, 4);
    return err == EVROverlayError_VROverlayError_None;
}

bool DashboardOverlay::UploadPanelTexture(const uint8_t* rgba) {
    if (!overlayFnTable_ || mainHandle_ == 0 || !rgba) {
        return false;
    }
    auto* fn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable_);

    if (d3dReady_ && d3dContext_ && panelTextures_[0] && panelTextures_[1] && fn->SetOverlayTexture) {
        // 乒乓双缓冲轮换：写入空闲纹理并立即 Flush，彻底避免与 Compositor 采样冲突
        ID3D11Texture2D* tex = panelTextures_[panelTexIndex_];
        panelTexIndex_ ^= 1u;

        d3dContext_->UpdateSubresource(tex, 0, nullptr, rgba, kPanelWidth * 4u, 0);
        d3dContext_->Flush();

        Texture_t vrTex{};
        vrTex.handle = static_cast<void*>(tex);
        vrTex.eType = ETextureType_TextureType_DirectX;
        vrTex.eColorSpace = EColorSpace_ColorSpace_Auto;
        const EVROverlayError err = fn->SetOverlayTexture(mainHandle_, &vrTex);
        d3dContext_->Flush();

        if (err == EVROverlayError_VROverlayError_None) {
            return true;
        }
    }

    // D3D11 不可用或提交异常时的安全回退路径
    const EVROverlayError err = fn->SetOverlayRaw(mainHandle_, const_cast<uint8_t*>(rgba), kPanelWidth, kPanelHeight, 4);
    return err == EVROverlayError_VROverlayError_None;
}

void DashboardOverlay::SetToast(const std::wstring& text, uint32_t argbColor, uint64_t nowMs) {
    toastText_ = text;
    toastColorArgb_ = argbColor;
    toastExpireTickMs_ = nowMs + kToastDurationMs;
    forceRedraw_ = true;
}

void DashboardOverlay::HandleClick(ControlId id,
                                   const DashboardRenderState& state,
                                   IpcClient& ipc,
                                   AppSettings& updatedSettings,
                                   bool& settingsChanged,
                                   bool& actionTriggered,
                                   uint64_t nowMs) {
    auto applyConfigUpdate = [&](const std::wstring& okToast) {
        SaveSettings(updatedSettings);
        settingsChanged = true;
        const IpcResult res = ipc.SetConfig(updatedSettings.driverConfig);
        if (res.connected && res.ok) {
            SetToast(okToast, 0xFF34D399u, nowMs);
        } else if (res.connected) {
            SetToast(L"配置已保存，驱动返回错误：" + res.errorText, 0xFFF87171u, nowMs);
        } else {
            SetToast(L"配置已保存（驱动离线，连接后自动同步）", 0xFFFBBF24u, nowMs);
        }
        actionTriggered = true;
    };

    switch (id) {
        case ControlId::HandCardLeft: {
            const auto nextTarget = (updatedSettings.targetHand == scf::ipc::TargetHand::Left)
                                        ? scf::ipc::TargetHand::Both
                                        : scf::ipc::TargetHand::Left;
            updatedSettings.targetHand = nextTarget;
            updatedSettings.driverConfig.joystickLockTarget = static_cast<uint8_t>(nextTarget);
            applyConfigUpdate(nextTarget == scf::ipc::TargetHand::Left ? L"已选中目标：仅左手" : L"已恢复目标：双手");
            break;
        }

        case ControlId::HandCardRight: {
            const auto nextTarget = (updatedSettings.targetHand == scf::ipc::TargetHand::Right)
                                        ? scf::ipc::TargetHand::Both
                                        : scf::ipc::TargetHand::Right;
            updatedSettings.targetHand = nextTarget;
            updatedSettings.driverConfig.joystickLockTarget = static_cast<uint8_t>(nextTarget);
            applyConfigUpdate(nextTarget == scf::ipc::TargetHand::Right ? L"已选中目标：仅右手" : L"已恢复目标：双手");
            break;
        }

        case ControlId::TargetBoth:
            updatedSettings.targetHand = scf::ipc::TargetHand::Both;
            updatedSettings.driverConfig.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Both);
            applyConfigUpdate(L"已切换作用目标：双手");
            break;

        case ControlId::TargetLeft:
            updatedSettings.targetHand = scf::ipc::TargetHand::Left;
            updatedSettings.driverConfig.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Left);
            applyConfigUpdate(L"已切换作用目标：仅左手");
            break;

        case ControlId::TargetRight:
            updatedSettings.targetHand = scf::ipc::TargetHand::Right;
            updatedSettings.driverConfig.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Right);
            applyConfigUpdate(L"已切换作用目标：仅右手");
            break;

        case ControlId::Preset3s:
        case ControlId::Preset5s:
        case ControlId::Preset10s:
        case ControlId::Preset30s: {
            const uint32_t sec =
                (id == ControlId::Preset3s) ? 3u :
                (id == ControlId::Preset5s) ? 5u :
                (id == ControlId::Preset10s) ? 10u : 30u;
            updatedSettings.countdownSeconds = sec;
            SaveSettings(updatedSettings);
            settingsChanged = true;
            SetToast(L"定时倒计时已设为 " + std::to_wstring(sec) + L" 秒", 0xFF22D3EEu, nowMs);
            break;
        }

        case ControlId::CardCountdown: {
            const uint32_t sec = std::clamp<uint32_t>(updatedSettings.countdownSeconds, 1u, 300u);
            const IpcResult res = ipc.StartCountdown(updatedSettings.targetHand, sec * 1000u);
            if (res.connected && res.ok) {
                SetToast(
                    L"已启动 " + std::to_wstring(sec) + L" 秒倒计时冻结（" +
                        TargetHandLabel(updatedSettings.targetHand) + L"），请关闭菜单摆好姿势",
                    0xFF22D3EEu,
                    nowMs);
            } else {
                SetToast(L"启动倒计时失败：" + res.errorText, 0xFFF43F5Eu, nowMs);
            }
            actionTriggered = true;
            break;
        }

        case ControlId::CardFreezeNow: {
            const IpcResult res = ipc.FreezeNow(updatedSettings.targetHand);
            if (res.connected && res.ok) {
                SetToast(
                    L"已立即冻结" + TargetHandLabel(updatedSettings.targetHand) + L"位姿",
                    0xFF22D3EEu,
                    nowMs);
            } else {
                SetToast(L"立即冻结失败：" + res.errorText, 0xFFF43F5Eu, nowMs);
            }
            actionTriggered = true;
            break;
        }

        case ControlId::CardUnfreezeAll: {
            const IpcResult res = ipc.Unfreeze(scf::ipc::TargetHand::Both);
            if (res.connected && res.ok) {
                SetToast(L"已解除全部手柄冻结，恢复实时追踪", 0xFF34D399u, nowMs);
            } else {
                SetToast(L"解除冻结失败：" + res.errorText, 0xFFF43F5Eu, nowMs);
            }
            actionTriggered = true;
            break;
        }

        case ControlId::RowLockJoystickAlways: {
            const bool next = (updatedSettings.driverConfig.lockJoystickAlways == 0);
            updatedSettings.driverConfig.lockJoystickAlways = next ? 1 : 0;
            updatedSettings.driverConfig.joystickLockTarget = static_cast<uint8_t>(updatedSettings.targetHand);
            applyConfigUpdate(
                next ? (L"已开启始终锁定摇杆（" + TargetHandLabel(updatedSettings.targetHand) + L"）")
                     : L"已关闭始终锁定摇杆");
            break;
        }

        case ControlId::ToggleLockJoystickWhenFrozen: {
            const bool next = (updatedSettings.driverConfig.lockJoystickWhenFrozen == 0);
            updatedSettings.driverConfig.lockJoystickWhenFrozen = next ? 1 : 0;
            applyConfigUpdate(next ? L"已开启：冻结手柄时联动锁定摇杆" : L"已关闭：冻结手柄时联动锁定摇杆");
            break;
        }

        case ControlId::ToggleDashboardBypass: {
            const bool next = (updatedSettings.driverConfig.autoUnfreezeOnDashboard == 0);
            updatedSettings.driverConfig.autoUnfreezeOnDashboard = next ? 1 : 0;
            applyConfigUpdate(next ? L"已开启：打开 SteamVR 菜单自动放行射线" : L"已关闭：打开 SteamVR 菜单自动放行射线");
            break;
        }

        default:
            (void)state;
            break;
    }
}

uint64_t DashboardOverlay::ComputeCoreVisualHash(const DashboardRenderState& state, uint64_t nowMs) const noexcept {
    uint64_t h = 14695981039346656037ull;
    h = Fnv1aMix(h, state.ipcConnected ? 1u : 0u);
    h = Fnv1aMix(h, state.driverStatus.poseHookActive);
    h = Fnv1aMix(h, state.driverStatus.inputHookActive);

    // 仅哈希界面实际展示的左右手核心状态，避免无关字段波动引起多余重绘
    HandViewInfo leftHand{};
    HandViewInfo rightHand{};
    bool anyFrozenOrBypass = false;
    bool anyCountdown = false;
    uint32_t minCountdownMs = 0;
    ExtractHandViews(state, leftHand, rightHand, anyFrozenOrBypass, anyCountdown, minCountdownMs);

    auto mixHand = [&](const HandViewInfo& hand) {
        h = Fnv1aMix(h, hand.connected ? 1u : 0u);
        if (hand.connected) {
            h = Fnv1aMix(h, static_cast<uint32_t>(hand.mode));
            h = Fnv1aMix(h, hand.joystickLocked ? 1u : 0u);
            h = Fnv1aMix(h, hand.joystickAxisCount);
            if (hand.mode == scf::ipc::FreezeMode::Countdown) {
                h = Fnv1aMix(h, hand.countdownRemainingMs / 100u);
            }
        }
    };
    mixHand(leftHand);
    mixHand(rightHand);
    h = Fnv1aMix(h, anyFrozenOrBypass ? 1u : 0u);
    h = Fnv1aMix(h, anyCountdown ? 1u : 0u);
    if (anyCountdown) {
        h = Fnv1aMix(h, minCountdownMs / 100u);
    }

    h = Fnv1aMix(h, static_cast<uint32_t>(state.settings.targetHand));
    h = Fnv1aMix(h, state.settings.countdownSeconds);
    h = Fnv1aMix(h, state.settings.driverConfig.autoUnfreezeOnDashboard);
    h = Fnv1aMix(h, state.settings.driverConfig.lockJoystickWhenFrozen);
    h = Fnv1aMix(h, state.settings.driverConfig.lockJoystickAlways);
    h = Fnv1aMix(h, state.settings.driverConfig.joystickLockTarget);

    // 按压态立即反馈，悬停态由外层单独节流
    h = Fnv1aMix(h, static_cast<uint64_t>(pressedId_));

    const bool toastActive = (!toastText_.empty() && nowMs < toastExpireTickMs_);
    h = Fnv1aMix(h, toastActive ? 1u : 0u);
    if (toastActive) {
        h = Fnv1aMix(h, toastColorArgb_);
        for (wchar_t ch : toastText_) {
            h = Fnv1aMix(h, static_cast<uint64_t>(ch));
        }
    }
    return h;
}

bool DashboardOverlay::RenderAndUploadPanel(const DashboardRenderState& state, uint64_t nowMs) {
    if (!overlayFnTable_ || mainHandle_ == 0 || !gdiplusStarted_) {
        return false;
    }

    Gdiplus::Bitmap bmp(static_cast<INT>(kPanelWidth), static_cast<INT>(kPanelHeight), PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

    // -------------------------------------------------------------------------
    // 1. 深邃碳墨工作台背景 + 顶部微弱冰川极光晕染
    // -------------------------------------------------------------------------
    {
        Gdiplus::LinearGradientBrush bgBrush(
            Gdiplus::Point(0, 0),
            Gdiplus::Point(0, static_cast<INT>(kPanelHeight)),
            palette::kBgTop,
            palette::kBgBottom);
        g.FillRectangle(&bgBrush, 0, 0, static_cast<INT>(kPanelWidth), static_cast<INT>(kPanelHeight));

        // 顶部柔和极光氛围光晕（克制通透，不抢前景信息）
        DrawRadialGlow(g, 190.0f, -20.0f, 360.0f, 190.0f, Gdiplus::Color(36, 34, 211, 238));
        DrawRadialGlow(g, 830.0f, -10.0f, 340.0f, 180.0f, Gdiplus::Color(30, 99, 102, 241));
        DrawRadialGlow(g, 512.0f, 650.0f, 420.0f, 160.0f, Gdiplus::Color(18, 14, 165, 233));

        // 顶部 1px 极细冰霜高光顶边
        Gdiplus::LinearGradientBrush topEdgeBrush(
            Gdiplus::PointF(0.0f, 0.0f),
            Gdiplus::PointF(static_cast<float>(kPanelWidth), 0.0f),
            Gdiplus::Color(0, 34, 211, 238),
            Gdiplus::Color(0, 99, 102, 241));
        Gdiplus::Color topColors[4] = {
            Gdiplus::Color(0, 34, 211, 238),
            Gdiplus::Color(150, 34, 211, 238),
            Gdiplus::Color(110, 129, 140, 248),
            Gdiplus::Color(0, 99, 102, 241),
        };
        Gdiplus::REAL topPos[4] = {0.0f, 0.28f, 0.72f, 1.0f};
        topEdgeBrush.SetInterpolationColors(topColors, topPos, 4);
        g.FillRectangle(&topEdgeBrush, 0.0f, 0.0f, static_cast<float>(kPanelWidth), 2.0f);
    }

    // -------------------------------------------------------------------------
    // 字体与通用文本格式
    // -------------------------------------------------------------------------
    Gdiplus::FontFamily fontFamily(L"Microsoft YaHei UI");
    Gdiplus::Font fontBrand(&fontFamily, 25.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontBrandCn(&fontFamily, 17.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font fontSubTitle(&fontFamily, 12.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font fontBadge(&fontFamily, 13.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontSection(&fontFamily, 16.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontLabel(&fontFamily, 13.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontHandTitle(&fontFamily, 15.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontHandState(&fontFamily, 22.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontTag(&fontFamily, 12.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontSegment(&fontFamily, 14.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontHeroTitle(&fontFamily, 28.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontActionTitle(&fontFamily, 19.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontActionSub(&fontFamily, 13.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font fontPolicyTitle(&fontFamily, 16.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fontPolicySub(&fontFamily, 12.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font fontFooter(&fontFamily, 13.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font fontFooterDim(&fontFamily, 12.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

    Gdiplus::StringFormat fmtLeftCenter;
    fmtLeftCenter.SetAlignment(Gdiplus::StringAlignmentNear);
    fmtLeftCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    Gdiplus::StringFormat fmtLeftTop;
    fmtLeftTop.SetAlignment(Gdiplus::StringAlignmentNear);
    fmtLeftTop.SetLineAlignment(Gdiplus::StringAlignmentNear);

    Gdiplus::StringFormat fmtCenter;
    fmtCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
    fmtCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    Gdiplus::StringFormat fmtRightCenter;
    fmtRightCenter.SetAlignment(Gdiplus::StringAlignmentFar);
    fmtRightCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    Gdiplus::SolidBrush brushPrimary(palette::kTextPrimary);
    Gdiplus::SolidBrush brushSecondary(palette::kTextSecondary);
    Gdiplus::SolidBrush brushMuted(palette::kTextMuted);
    Gdiplus::SolidBrush brushDim(palette::kTextDim);

    // 解析控制器与状态摘要
    HandViewInfo leftHand{};
    HandViewInfo rightHand{};
    bool anyFrozenOrBypass = false;
    bool anyCountdown = false;
    uint32_t minCountdownMs = 0;
    ExtractHandViews(state, leftHand, rightHand, anyFrozenOrBypass, anyCountdown, minCountdownMs);

    auto findHitRect = [&](ControlId id) -> RectF {
        const auto it = std::find_if(hitRegions_.begin(), hitRegions_.end(), [id](const HitRegion& r) {
            return r.id == id;
        });
        return (it != hitRegions_.end()) ? it->rect : RectF{};
    };

    // -------------------------------------------------------------------------
    // 2. 顶部轻盈导航栏（y: 20 .. 86）
    // -------------------------------------------------------------------------
    {
        // 原创渐变徽标块（冰川青 -> 靛蓝）
        FillRoundedRectGradient(
            g, 28.0f, 23.0f, 48.0f, 48.0f, 13.0f,
            palette::kCyanDeep, palette::kIndigo, true);
        StrokeRoundedRect(g, 28.5f, 23.5f, 47.0f, 47.0f, 12.5f, Gdiplus::Color(115, 224, 248, 255), 1.2f);
        DrawFreezeLogo(
            g, 52.0f, 47.0f, 15.0f,
            Gdiplus::Color(255, 232, 250, 255),
            Gdiplus::Color(255, 255, 255, 255),
            2.2f);

        // 标题名称与副标
        g.DrawString(L"控制器冻结", -1, &fontBrand, Gdiplus::RectF(88.0f, 20.0f, 156.0f, 32.0f), &fmtLeftCenter, &brushPrimary);
        g.DrawString(L"/  Controller Freeze", -1, &fontBrandCn, Gdiplus::RectF(236.0f, 23.0f, 210.0f, 28.0f), &fmtLeftCenter, &brushMuted);
        g.DrawString(
            L"SteamVR 控制器位姿定格与摇杆防漂移工作台",
            -1,
            &fontSubTitle,
            Gdiplus::RectF(88.0f, 52.0f, 390.0f, 20.0f),
            &fmtLeftCenter,
            &brushDim);

        // 右侧连接状态胶囊徽章
        std::wstring badgeText;
        Gdiplus::Color badgeDotColor = palette::kRose;
        Gdiplus::Color badgeBorder(95, 244, 63, 94);
        Gdiplus::Color badgeBg(255, 26, 20, 32);

        if (!state.ipcConnected) {
            badgeText = L"驱动离线 · 请检查加载项";
            badgeDotColor = palette::kRose;
            badgeBorder = Gdiplus::Color(115, 244, 63, 94);
            badgeBg = Gdiplus::Color(255, 34, 19, 29);
        } else if (!state.driverStatus.poseHookActive) {
            badgeText = L"驱动已连接 · Hook 未激活";
            badgeDotColor = palette::kAmber;
            badgeBorder = Gdiplus::Color(115, 245, 158, 11);
            badgeBg = Gdiplus::Color(255, 33, 27, 19);
        } else {
            badgeText = state.driverStatus.inputHookActive
                            ? L"驱动在线 · 位姿/摇杆 Hook OK"
                            : L"驱动在线 · 位姿 Hook OK";
            badgeDotColor = palette::kEmerald;
            badgeBorder = Gdiplus::Color(110, 16, 185, 129);
            badgeBg = Gdiplus::Color(255, 15, 31, 35);
        }

        const float badgeW = 286.0f;
        const float badgeH = 38.0f;
        const float badgeX = static_cast<float>(kPanelWidth) - 28.0f - badgeW;
        const float badgeY = 28.0f;

        FillRoundedRect(g, badgeX, badgeY, badgeW, badgeH, 19.0f, badgeBg);
        StrokeRoundedRect(g, badgeX + 0.5f, badgeY + 0.5f, badgeW - 1.0f, badgeH - 1.0f, 19.0f, badgeBorder, 1.2f);

        // 双层脉冲质感状态圆点
        const float dotCx = badgeX + 20.0f;
        const float dotCy = badgeY + badgeH * 0.5f;
        Gdiplus::SolidBrush haloBrush(Gdiplus::Color(64, badgeDotColor.GetR(), badgeDotColor.GetG(), badgeDotColor.GetB()));
        g.FillEllipse(&haloBrush, dotCx - 8.0f, dotCy - 8.0f, 16.0f, 16.0f);
        Gdiplus::SolidBrush dotBrush(badgeDotColor);
        g.FillEllipse(&dotBrush, dotCx - 4.2f, dotCy - 4.2f, 8.4f, 8.4f);

        Gdiplus::SolidBrush badgeTextBrush(palette::kTextSecondary);
        g.DrawString(
            badgeText.c_str(),
            -1,
            &fontBadge,
            Gdiplus::RectF(badgeX + 35.0f, badgeY, badgeW - 45.0f, badgeH),
            &fmtLeftCenter,
            &badgeTextBrush);

        // 导航栏底部渐变分隔线
        Gdiplus::LinearGradientBrush divBrush(
            Gdiplus::PointF(28.0f, 86.0f),
            Gdiplus::PointF(static_cast<float>(kPanelWidth) - 28.0f, 86.0f),
            Gdiplus::Color(0, 148, 163, 184),
            Gdiplus::Color(0, 148, 163, 184));
        Gdiplus::Color divColors[3] = {
            Gdiplus::Color(15, 148, 163, 184),
            Gdiplus::Color(55, 148, 163, 184),
            Gdiplus::Color(15, 148, 163, 184),
        };
        Gdiplus::REAL divPos[3] = {0.0f, 0.5f, 1.0f};
        divBrush.SetInterpolationColors(divColors, divPos, 3);
        g.FillRectangle(&divBrush, 28.0f, 86.0f, static_cast<float>(kPanelWidth) - 56.0f, 1.0f);
    }

    // -------------------------------------------------------------------------
    // 3. 左栏上半：左右手独立实时状态双小卡（y: 102 .. 220）
    // -------------------------------------------------------------------------
    auto drawHandCard = [&](ControlId id,
                            const std::wstring& title,
                            const std::wstring& handCode,
                            const HandViewInfo& hand,
                            bool isTargeted) {
        const RectF rc = findHitRect(id);
        const bool hovered = (hoverId_ == id);
        const bool pressed = (pressedId_ == id);

        std::wstring statusText;
        Gdiplus::Color accentColor;
        GetHandModeVisual(hand, state.ipcConnected, statusText, accentColor);

        Gdiplus::Color cardFill = isTargeted ? Gdiplus::Color(255, 22, 33, 52) : palette::kPanelSurface;
        if (pressed) {
            cardFill = ShiftBrightness(cardFill, -10);
        } else if (hovered) {
            cardFill = ShiftBrightness(cardFill, 12);
        }

        FillRoundedRect(g, rc.x, rc.y, rc.w, rc.h, 16.0f, cardFill);

        // 选中目标态顶部极微光晕
        if (isTargeted) {
            Gdiplus::GraphicsState saved = g.Save();
            Gdiplus::GraphicsPath clip;
            AddRoundedRectPath(clip, rc.x, rc.y, rc.w, rc.h, 16.0f);
            g.SetClip(&clip);
            DrawRadialGlow(g, rc.x + rc.w * 0.85f, rc.y + 12.0f, 110.0f, 65.0f,
                           Gdiplus::Color(32, 34, 211, 238));
            g.Restore(saved);
        }

        const Gdiplus::Color borderCol = hovered
                                             ? palette::kBorderHover
                                             : (isTargeted ? Gdiplus::Color(115, 56, 189, 248) : palette::kBorderSubtle);
        StrokeRoundedRect(g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 16.0f, borderCol, hovered ? 2.0f : 1.1f);

        // 左侧语义色灯条
        FillRoundedRect(g, rc.x + 12.0f, rc.y + 16.0f, 4.5f, rc.h - 32.0f, 2.25f, accentColor);

        // 顶部行：L/R 徽章 + 手柄名 + 目标角标
        FillRoundedRect(g, rc.x + 28.0f, rc.y + 15.0f, 24.0f, 22.0f, 6.0f,
                        isTargeted ? Gdiplus::Color(55, 34, 211, 238) : Gdiplus::Color(35, 148, 163, 184));
        Gdiplus::SolidBrush codeBrush(isTargeted ? palette::kCyan : palette::kTextMuted);
        g.DrawString(handCode.c_str(), -1, &fontTag, Gdiplus::RectF(rc.x + 28.0f, rc.y + 15.0f, 24.0f, 22.0f), &fmtCenter, &codeBrush);

        g.DrawString(title.c_str(), -1, &fontHandTitle, Gdiplus::RectF(rc.x + 59.0f, rc.y + 14.0f, 130.0f, 24.0f), &fmtLeftCenter, &brushPrimary);

        // 右上角目标角标
        const std::wstring targetTag = isTargeted ? L"当前目标" : L"点击选中";
        const float tagW = 72.0f;
        const float tagX = rc.x + rc.w - tagW - 14.0f;
        FillRoundedRect(g, tagX, rc.y + 15.0f, tagW, 22.0f, 11.0f,
                        isTargeted ? Gdiplus::Color(46, 34, 211, 238) : Gdiplus::Color(24, 148, 163, 184));
        Gdiplus::SolidBrush tagBrush(isTargeted ? palette::kCyan : palette::kTextDim);
        g.DrawString(targetTag.c_str(), -1, &fontTag, Gdiplus::RectF(tagX, rc.y + 15.0f, tagW, 22.0f), &fmtCenter, &tagBrush);

        // 中部主状态大字
        Gdiplus::SolidBrush stateBrush(accentColor);
        g.DrawString(statusText.c_str(), -1, &fontHandState, Gdiplus::RectF(rc.x + 28.0f, rc.y + 44.0f, rc.w - 42.0f, 32.0f), &fmtLeftCenter, &stateBrush);

        // 若处于倒计时，在状态下方画一条紧凑进度条
        if (hand.connected && hand.mode == scf::ipc::FreezeMode::Countdown) {
            const float totalMs = static_cast<float>(std::max<uint32_t>(state.settings.countdownSeconds, 1u) * 1000u);
            const float ratio = std::clamp(static_cast<float>(hand.countdownRemainingMs) / totalMs, 0.0f, 1.0f);
            const float barX = rc.x + 28.0f;
            const float barY = rc.y + 78.0f;
            const float barW = rc.w - 44.0f;
            FillRoundedRect(g, barX, barY, barW, 4.0f, 2.0f, Gdiplus::Color(45, 245, 158, 11));
            if (ratio > 0.01f) {
                FillRoundedRect(g, barX, barY, std::max(6.0f, barW * ratio), 4.0f, 2.0f, palette::kAmber);
            }
        }

        // 底部摇杆状态 + 设备信息
        const float footY = rc.y + 86.0f;
        const bool joyLocked = (hand.connected && hand.joystickLocked);
        const std::wstring joyText = !hand.connected
                                         ? L"摇杆未就绪"
                                         : (joyLocked ? L"摇杆已锁" : L"摇杆正常");
        const float pillW = joyLocked ? 74.0f : 76.0f;
        FillRoundedRect(g, rc.x + 28.0f, footY, pillW, 21.0f, 10.5f,
                        joyLocked ? Gdiplus::Color(48, 34, 211, 238) : Gdiplus::Color(22, 148, 163, 184));
        Gdiplus::SolidBrush joyBrush(joyLocked ? palette::kCyan : palette::kTextMuted);
        g.DrawString(joyText.c_str(), -1, &fontTag, Gdiplus::RectF(rc.x + 28.0f, footY, pillW, 21.0f), &fmtCenter, &joyBrush);

        std::wstring rightMeta;
        if (hand.connected) {
            if (hand.joystickAxisCount > 0) {
                rightMeta = L"摇杆轴 " + std::to_wstring(hand.joystickAxisCount);
            } else if (!hand.serialTail.empty()) {
                rightMeta = hand.serialTail;
            }
        }
        if (!rightMeta.empty()) {
            g.DrawString(
                rightMeta.c_str(),
                -1,
                &fontFooterDim,
                Gdiplus::RectF(rc.x + 110.0f, footY, rc.w - 126.0f, 21.0f),
                &fmtRightCenter,
                &brushDim);
        }
    };

    const bool leftTargeted =
        (state.settings.targetHand == scf::ipc::TargetHand::Both ||
         state.settings.targetHand == scf::ipc::TargetHand::Left);
    const bool rightTargeted =
        (state.settings.targetHand == scf::ipc::TargetHand::Both ||
         state.settings.targetHand == scf::ipc::TargetHand::Right);

    drawHandCard(ControlId::HandCardLeft, L"左手控制器", L"L", leftHand, leftTargeted);
    drawHandCard(ControlId::HandCardRight, L"右手控制器", L"R", rightHand, rightTargeted);

    // -------------------------------------------------------------------------
    // 4. 左栏下半：核心动作控制台容器（x: 28..632, y: 236..564）
    // -------------------------------------------------------------------------
    {
        const float cx = 28.0f;
        const float cy = 236.0f;
        const float cw = 604.0f;
        const float ch = 328.0f;

        FillRoundedRect(g, cx, cy, cw, ch, 18.0f, palette::kPanelSurface);
        StrokeRoundedRect(g, cx + 0.5f, cy + 0.5f, cw - 1.0f, ch - 1.0f, 18.0f, palette::kBorderSubtle, 1.1f);

        // 分段标签
        g.DrawString(L"作用目标", -1, &fontLabel, Gdiplus::RectF(48.0f, 252.0f, 140.0f, 22.0f), &fmtLeftCenter, &brushMuted);
        g.DrawString(L"倒计时长", -1, &fontLabel, Gdiplus::RectF(324.0f, 252.0f, 140.0f, 22.0f), &fmtLeftCenter, &brushMuted);

        // 两个分段条的深色凹槽
        FillRoundedRect(g, 48.0f, 278.0f, 256.0f, 46.0f, 12.0f, palette::kWellSurface);
        StrokeRoundedRect(g, 48.5f, 278.5f, 255.0f, 45.0f, 12.0f, palette::kBorderSubtle, 1.0f);

        FillRoundedRect(g, 324.0f, 278.0f, 288.0f, 46.0f, 12.0f, palette::kWellSurface);
        StrokeRoundedRect(g, 324.5f, 278.5f, 287.0f, 45.0f, 12.0f, palette::kBorderSubtle, 1.0f);

        auto drawSegmentItem = [&](ControlId id, const std::wstring& label, bool active) {
            const RectF rc = findHitRect(id);
            const bool hovered = (hoverId_ == id);
            const bool pressed = (pressedId_ == id);

            if (active) {
                FillRoundedRectGradient(
                    g, rc.x, rc.y, rc.w, rc.h, 9.0f,
                    pressed ? Gdiplus::Color(255, 8, 132, 196) : Gdiplus::Color(255, 14, 165, 233),
                    pressed ? Gdiplus::Color(255, 45, 78, 190) : Gdiplus::Color(255, 59, 130, 246),
                    true);
                StrokeRoundedRect(g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 9.0f,
                                  hovered ? palette::kBorderHover : Gdiplus::Color(120, 186, 230, 253), hovered ? 1.8f : 1.0f);
            } else if (hovered || pressed) {
                FillRoundedRect(g, rc.x, rc.y, rc.w, rc.h, 9.0f,
                                pressed ? Gdiplus::Color(255, 22, 34, 54) : Gdiplus::Color(255, 28, 41, 64));
                StrokeRoundedRect(g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 9.0f,
                                  Gdiplus::Color(120, 125, 211, 252), 1.2f);
            }

            Gdiplus::SolidBrush txtBrush(active ? palette::kTextPrimary : (hovered ? palette::kTextSecondary : palette::kTextMuted));
            g.DrawString(label.c_str(), -1, &fontSegment, Gdiplus::RectF(rc.x, rc.y, rc.w, rc.h), &fmtCenter, &txtBrush);
        };

        drawSegmentItem(ControlId::TargetBoth, L"双手", state.settings.targetHand == scf::ipc::TargetHand::Both);
        drawSegmentItem(ControlId::TargetLeft, L"左手", state.settings.targetHand == scf::ipc::TargetHand::Left);
        drawSegmentItem(ControlId::TargetRight, L"右手", state.settings.targetHand == scf::ipc::TargetHand::Right);

        drawSegmentItem(ControlId::Preset3s, L"3s", state.settings.countdownSeconds == 3u);
        drawSegmentItem(ControlId::Preset5s, L"5s", state.settings.countdownSeconds == 5u);
        drawSegmentItem(ControlId::Preset10s, L"10s", state.settings.countdownSeconds == 10u);
        drawSegmentItem(ControlId::Preset30s, L"30s", state.settings.countdownSeconds == 30u);

        const std::wstring targetText = TargetHandLabel(state.settings.targetHand);

        // 主按钮：定时冻结（冰川青 -> 靛蓝渐变；倒计时态转暖琥珀渐变）
        {
            const RectF rc = findHitRect(ControlId::CardCountdown);
            const bool hovered = (hoverId_ == ControlId::CardCountdown);
            const bool pressed = (pressedId_ == ControlId::CardCountdown);

            Gdiplus::Color gradStart = anyCountdown ? Gdiplus::Color(255, 217, 119, 6) : Gdiplus::Color(255, 6, 148, 218);
            Gdiplus::Color gradEnd = anyCountdown ? Gdiplus::Color(255, 168, 72, 10) : Gdiplus::Color(255, 49, 76, 214);
            if (pressed) {
                gradStart = ShiftBrightness(gradStart, -18);
                gradEnd = ShiftBrightness(gradEnd, -18);
            } else if (hovered) {
                gradStart = ShiftBrightness(gradStart, 16);
                gradEnd = ShiftBrightness(gradEnd, 16);
            }

            FillRoundedRectGradient(g, rc.x, rc.y, rc.w, rc.h, 16.0f, gradStart, gradEnd, true);

            // 精致的右上角半透明几何光环装饰（仅裁剪在按钮内部）
            {
                Gdiplus::GraphicsState saved = g.Save();
                Gdiplus::GraphicsPath clip;
                AddRoundedRectPath(clip, rc.x, rc.y, rc.w, rc.h, 16.0f);
                g.SetClip(&clip);
                Gdiplus::Pen decoPen(Gdiplus::Color(36, 255, 255, 255), 1.6f);
                g.DrawEllipse(&decoPen, rc.x + rc.w - 92.0f, rc.y - 36.0f, 128.0f, 128.0f);
                g.DrawEllipse(&decoPen, rc.x + rc.w - 64.0f, rc.y - 8.0f, 72.0f, 72.0f);
                g.Restore(saved);
            }

            StrokeRoundedRect(
                g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 16.0f,
                hovered ? Gdiplus::Color(255, 224, 248, 255) : Gdiplus::Color(110, 186, 230, 253),
                hovered ? 2.2f : 1.2f);

            // 左上图标圆章
            FillRoundedRect(g, rc.x + 22.0f, rc.y + 20.0f, 40.0f, 40.0f, 11.0f, Gdiplus::Color(48, 255, 255, 255));
            DrawTimerIcon(g, rc.x + 42.0f, rc.y + 41.0f, 10.5f, palette::kTextPrimary);

            std::wstring heroTitle = L"定时冻结";
            if (anyCountdown) {
                wchar_t buf[32] = {};
                swprintf(buf, std::size(buf), L"倒计时 %.1fs", static_cast<double>(minCountdownMs) / 1000.0);
                heroTitle = buf;
            }
            const std::wstring heroSub =
                std::to_wstring(state.settings.countdownSeconds) + L" 秒后自动锁定" + targetText + L"位姿";

            g.DrawString(heroTitle.c_str(), -1, &fontHeroTitle, Gdiplus::RectF(rc.x + 22.0f, rc.y + 72.0f, rc.w - 40.0f, 40.0f), &fmtLeftCenter, &brushPrimary);

            Gdiplus::SolidBrush heroSubBrush(Gdiplus::Color(235, 224, 242, 254));
            g.DrawString(heroSub.c_str(), -1, &fontActionSub, Gdiplus::RectF(rc.x + 22.0f, rc.y + 114.0f, rc.w - 40.0f, 24.0f), &fmtLeftCenter, &heroSubBrush);

            // 底部提示小药丸
            const float chipY = rc.y + 150.0f;
            FillRoundedRect(g, rc.x + 22.0f, chipY, rc.w - 44.0f, 28.0f, 14.0f, Gdiplus::Color(58, 7, 15, 32));
            Gdiplus::SolidBrush chipBrush(Gdiplus::Color(230, 226, 242, 255));
            const std::wstring chipText = anyCountdown ? L"倒计时进行中 · 再次点击可重新计时" : L"点击开始 · 随后关闭菜单摆好姿势";
            g.DrawString(chipText.c_str(), -1, &fontTag, Gdiplus::RectF(rc.x + 22.0f, chipY, rc.w - 44.0f, 28.0f), &fmtCenter, &chipBrush);
        }

        // 右上按钮：立即冻结
        {
            const RectF rc = findHitRect(ControlId::CardFreezeNow);
            const bool hovered = (hoverId_ == ControlId::CardFreezeNow);
            const bool pressed = (pressedId_ == ControlId::CardFreezeNow);

            Gdiplus::Color fill = Gdiplus::Color(255, 20, 38, 58);
            if (pressed) {
                fill = ShiftBrightness(fill, -12);
            } else if (hovered) {
                fill = ShiftBrightness(fill, 15);
            }

            FillRoundedRect(g, rc.x, rc.y, rc.w, rc.h, 14.0f, fill);
            StrokeRoundedRect(
                g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 14.0f,
                hovered ? palette::kBorderHover : Gdiplus::Color(95, 56, 189, 248),
                hovered ? 2.0f : 1.1f);

            // 图标徽章
            FillRoundedRect(g, rc.x + 16.0f, rc.y + 24.0f, 42.0f, 42.0f, 11.0f, Gdiplus::Color(44, 34, 211, 238));
            DrawAnchorLockIcon(g, rc.x + 37.0f, rc.y + 45.0f, 11.0f, palette::kCyan);

            g.DrawString(L"立即冻结", -1, &fontActionTitle, Gdiplus::RectF(rc.x + 68.0f, rc.y + 18.0f, rc.w - 78.0f, 28.0f), &fmtLeftCenter, &brushPrimary);
            g.DrawString((L"即刻锁定" + targetText + L"位姿").c_str(), -1, &fontActionSub, Gdiplus::RectF(rc.x + 68.0f, rc.y + 48.0f, rc.w - 78.0f, 24.0f), &fmtLeftCenter, &brushMuted);
        }

        // 右下按钮：全部解冻（冻结/倒计时态转为醒目珊瑚红渐变）
        {
            const RectF rc = findHitRect(ControlId::CardUnfreezeAll);
            const bool hovered = (hoverId_ == ControlId::CardUnfreezeAll);
            const bool pressed = (pressedId_ == ControlId::CardUnfreezeAll);
            const bool highlight = (anyFrozenOrBypass || anyCountdown);

            if (highlight) {
                Gdiplus::Color c1(255, 225, 29, 72);
                Gdiplus::Color c2(255, 168, 18, 56);
                if (pressed) {
                    c1 = ShiftBrightness(c1, -18);
                    c2 = ShiftBrightness(c2, -18);
                } else if (hovered) {
                    c1 = ShiftBrightness(c1, 16);
                    c2 = ShiftBrightness(c2, 16);
                }
                FillRoundedRectGradient(g, rc.x, rc.y, rc.w, rc.h, 14.0f, c1, c2, true);
                StrokeRoundedRect(
                    g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 14.0f,
                    hovered ? Gdiplus::Color(255, 255, 212, 220) : Gdiplus::Color(150, 253, 164, 175),
                    hovered ? 2.2f : 1.2f);
            } else {
                Gdiplus::Color fill = palette::kCardSurface;
                if (pressed) {
                    fill = ShiftBrightness(fill, -10);
                } else if (hovered) {
                    fill = ShiftBrightness(fill, 14);
                }
                FillRoundedRect(g, rc.x, rc.y, rc.w, rc.h, 14.0f, fill);
                StrokeRoundedRect(
                    g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 14.0f,
                    hovered ? palette::kBorderHover : palette::kBorderSoft,
                    hovered ? 2.0f : 1.0f);
            }

            FillRoundedRect(g, rc.x + 16.0f, rc.y + 24.0f, 42.0f, 42.0f, 11.0f,
                            highlight ? Gdiplus::Color(52, 255, 255, 255) : Gdiplus::Color(30, 148, 163, 184));
            DrawUnlockIcon(g, rc.x + 37.0f, rc.y + 45.0f, 10.5f, highlight ? palette::kTextPrimary : palette::kTextSecondary);

            g.DrawString(L"全部解冻", -1, &fontActionTitle, Gdiplus::RectF(rc.x + 68.0f, rc.y + 18.0f, rc.w - 78.0f, 28.0f), &fmtLeftCenter, &brushPrimary);
            Gdiplus::SolidBrush subBrush(highlight ? Gdiplus::Color(235, 255, 228, 233) : palette::kTextMuted);
            g.DrawString(L"恢复双手实时追踪", -1, &fontActionSub, Gdiplus::RectF(rc.x + 68.0f, rc.y + 48.0f, rc.w - 78.0f, 24.0f), &fmtLeftCenter, &subBrush);
        }
    }

    // -------------------------------------------------------------------------
    // 5. 右栏：防漂移与交互策略侧栏（x: 652..996, y: 102..564）
    // -------------------------------------------------------------------------
    {
        const float sx = 652.0f;
        const float sy = 102.0f;
        const float sw = 344.0f;
        const float sh = 462.0f;

        FillRoundedRect(g, sx, sy, sw, sh, 18.0f, palette::kPanelSurface);
        StrokeRoundedRect(g, sx + 0.5f, sy + 0.5f, sw - 1.0f, sh - 1.0f, 18.0f, palette::kBorderSubtle, 1.1f);

        // 侧栏标题与装饰短竖条
        FillRoundedRect(g, sx + 18.0f, sy + 20.0f, 4.0f, 20.0f, 2.0f, palette::kCyan);
        g.DrawString(L"防漂移与交互策略", -1, &fontSection, Gdiplus::RectF(sx + 30.0f, sy + 17.0f, 220.0f, 26.0f), &fmtLeftCenter, &brushPrimary);
        g.DrawString(L"与桌面端和驱动配置实时同步", -1, &fontFooterDim, Gdiplus::RectF(sx + 30.0f, sy + 43.0f, 280.0f, 18.0f), &fmtLeftCenter, &brushDim);

        auto drawPolicyCard = [&](ControlId id,
                                  const std::wstring& title,
                                  const std::wstring& desc,
                                  bool enabled,
                                  int iconType) {
            const RectF rc = findHitRect(id);
            const bool hovered = (hoverId_ == id);
            const bool pressed = (pressedId_ == id);

            Gdiplus::Color fill = enabled ? Gdiplus::Color(255, 22, 35, 55) : palette::kCardSurfaceAlt;
            if (pressed) {
                fill = ShiftBrightness(fill, -10);
            } else if (hovered) {
                fill = ShiftBrightness(fill, 13);
            }

            FillRoundedRect(g, rc.x, rc.y, rc.w, rc.h, 14.0f, fill);

            const Gdiplus::Color border = hovered
                                              ? palette::kBorderHover
                                              : (enabled ? Gdiplus::Color(110, 34, 211, 238) : palette::kBorderSubtle);
            StrokeRoundedRect(g, rc.x + 0.5f, rc.y + 0.5f, rc.w - 1.0f, rc.h - 1.0f, 14.0f, border, hovered ? 2.0f : 1.0f);

            // 左侧圆角图标框
            const float iconBoxX = rc.x + 14.0f;
            const float iconBoxY = rc.y + 18.0f;
            FillRoundedRect(g, iconBoxX, iconBoxY, 38.0f, 38.0f, 10.0f,
                            enabled ? Gdiplus::Color(46, 34, 211, 238) : Gdiplus::Color(28, 148, 163, 184));
            const Gdiplus::Color iconColor = enabled ? palette::kCyan : palette::kTextMuted;
            if (iconType == 0) {
                DrawJoystickIcon(g, iconBoxX + 19.0f, iconBoxY + 19.0f, 10.0f, iconColor, true);
            } else if (iconType == 1) {
                DrawJoystickIcon(g, iconBoxX + 19.0f, iconBoxY + 19.0f, 10.0f, iconColor, false);
            } else {
                DrawDashboardRayIcon(g, iconBoxX + 19.0f, iconBoxY + 19.0f, 10.0f, iconColor);
            }

            // 标题 + 右侧药丸开关
            g.DrawString(title.c_str(), -1, &fontPolicyTitle, Gdiplus::RectF(rc.x + 62.0f, rc.y + 20.0f, 174.0f, 28.0f), &fmtLeftCenter, &brushPrimary);
            DrawPillSwitch(g, rc.x + rc.w - 64.0f, rc.y + 22.0f, 48.0f, 26.0f, enabled, hovered);

            // 下方简明说明（留足宽度，支持自动换行）
            g.DrawString(
                desc.c_str(),
                -1,
                &fontPolicySub,
                Gdiplus::RectF(rc.x + 16.0f, rc.y + 64.0f, rc.w - 32.0f, 40.0f),
                &fmtLeftTop,
                enabled ? &brushSecondary : &brushMuted);
        };

        const bool lockAlways = (state.settings.driverConfig.lockJoystickAlways != 0);
        const bool lockWhenFrozen = (state.settings.driverConfig.lockJoystickWhenFrozen != 0);
        const bool dashBypass = (state.settings.driverConfig.autoUnfreezeOnDashboard != 0);

        drawPolicyCard(
            ControlId::RowLockJoystickAlways,
            L"始终锁定摇杆",
            L"独立防漂移，不冻结手位时也锁定" + TargetHandLabel(state.settings.targetHand) + L"摇杆输入",
            lockAlways,
            0);

        drawPolicyCard(
            ControlId::ToggleLockJoystickWhenFrozen,
            L"冻结时锁摇杆",
            L"手柄处于冻结状态时联动屏蔽摇杆微漂移",
            lockWhenFrozen,
            1);

        drawPolicyCard(
            ControlId::ToggleDashboardBypass,
            L"菜单自动解冻",
            L"呼出 SteamVR 系统菜单时临时恢复手柄射线",
            dashBypass,
            2);
    }

    // -------------------------------------------------------------------------
    // 6. 底栏极简状态反馈条（y: 580 .. 622）
    // -------------------------------------------------------------------------
    {
        const float fx = 28.0f;
        const float fy = 580.0f;
        const float fw = static_cast<float>(kPanelWidth) - 56.0f;
        const float fh = 42.0f;

        const bool toastActive = (!toastText_.empty() && nowMs < toastExpireTickMs_);
        Gdiplus::Color toastColor(toastColorArgb_);

        FillRoundedRect(g, fx, fy, fw, fh, 12.0f, palette::kFooterSurface);
        StrokeRoundedRect(
            g, fx + 0.5f, fy + 0.5f, fw - 1.0f, fh - 1.0f, 12.0f,
            toastActive ? Gdiplus::Color(110, toastColor.GetR(), toastColor.GetG(), toastColor.GetB()) : palette::kBorderSubtle,
            1.0f);

        const float dotX = fx + 18.0f;
        const float dotY = fy + fh * 0.5f;
        Gdiplus::Color dotCol = toastActive ? toastColor : palette::kCyan;
        Gdiplus::SolidBrush dotBrush(dotCol);
        g.FillEllipse(&dotBrush, dotX - 4.0f, dotY - 4.0f, 8.0f, 8.0f);

        if (toastActive) {
            Gdiplus::SolidBrush toastBrush(toastColor);
            g.DrawString(
                toastText_.c_str(),
                -1,
                &fontFooter,
                Gdiplus::RectF(fx + 32.0f, fy, fw - 220.0f, fh),
                &fmtLeftCenter,
                &toastBrush);
        } else {
            g.DrawString(
                L"激光点选手卡或分段条选择目标 · 启动定时冻结后关闭菜单摆好姿势",
                -1,
                &fontFooter,
                Gdiplus::RectF(fx + 32.0f, fy, fw - 230.0f, fh),
                &fmtLeftCenter,
                &brushMuted);
        }

        g.DrawString(
            L"设置与桌面端实时同步",
            -1,
            &fontFooterDim,
            Gdiplus::RectF(fx + fw - 190.0f, fy, 174.0f, fh),
            &fmtRightCenter,
            &brushDim);
    }

    if (!CopyBitmapToRgba(bmp, kPanelWidth, kPanelHeight, panelRgbaBuffer_)) {
        return false;
    }

    return UploadPanelTexture(panelRgbaBuffer_.data());
}

void DashboardOverlay::Update(const DashboardRenderState& state,
                              IpcClient& ipc,
                              AppSettings& updatedSettings,
                              bool& settingsChanged,
                              bool& actionTriggered) {
    settingsChanged = false;
    actionTriggered = false;
    updatedSettings = state.settings;

    if (!overlayFnTable_ || mainHandle_ == 0) {
        return;
    }

    auto* fn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable_);
    const uint64_t nowMs = GetTickCount64();

    // 1. 批量消费面板上的手柄激光鼠标事件，对 MouseMove 只取最终坐标以避免帧内 hover 反复震荡
    bool hasPendingMove = false;
    float lastMoveX = 0.0f;
    float lastMoveY = 0.0f;

    VREvent_t ev{};
    while (fn->PollNextOverlayEvent(mainHandle_, &ev, static_cast<uint32_t>(sizeof(ev)))) {
        switch (ev.eventType) {
            case EVREventType_VREvent_MouseMove: {
                lastMoveX = ev.data.mouse.x;
                // OpenVR 鼠标坐标原点在左下角（Y 向上），GDI+ 原点在左上角（Y 向下）
                lastMoveY = static_cast<float>(kPanelHeight) - ev.data.mouse.y;
                hasPendingMove = true;
                break;
            }
            case EVREventType_VREvent_MouseButtonDown: {
                if (ev.data.mouse.button == EVRMouseButton_VRMouseButton_Left) {
                    const float uiX = ev.data.mouse.x;
                    const float uiY = static_cast<float>(kPanelHeight) - ev.data.mouse.y;
                    hoverId_ = HitTest(uiX, uiY);
                    pressedId_ = hoverId_;
                    hasPendingMove = false;
                    forceRedraw_ = true;
                }
                break;
            }
            case EVREventType_VREvent_MouseButtonUp: {
                if (ev.data.mouse.button == EVRMouseButton_VRMouseButton_Left) {
                    const float uiX = ev.data.mouse.x;
                    const float uiY = static_cast<float>(kPanelHeight) - ev.data.mouse.y;
                    const ControlId hit = HitTest(uiX, uiY);
                    hoverId_ = hit;
                    const ControlId clicked = (pressedId_ != ControlId::None && pressedId_ == hit)
                                                  ? hit
                                                  : ControlId::None;
                    pressedId_ = ControlId::None;
                    hasPendingMove = false;
                    if (clicked != ControlId::None) {
                        HandleClick(clicked, state, ipc, updatedSettings, settingsChanged, actionTriggered, nowMs);
                    }
                    forceRedraw_ = true;
                }
                break;
            }
            case EVREventType_VREvent_OverlayShown:
                forceRedraw_ = true;
                break;
            case EVREventType_VREvent_OverlayHidden:
                hoverId_ = ControlId::None;
                pressedId_ = ControlId::None;
                hasPendingMove = false;
                break;
            default:
                break;
        }
    }

    if (hasPendingMove) {
        hoverId_ = HitTest(lastMoveX, lastMoveY);
    }

    // 2. 仅当面板可见时评估重绘：核心状态/点击立即重绘，纯 hover 变化做轻量 33ms 节流
    const bool visible = IsPanelVisible();
    if (visible && !wasVisible_) {
        forceRedraw_ = true;
    }
    wasVisible_ = visible;

    if (!visible) {
        return;
    }

    DashboardRenderState renderState = state;
    if (settingsChanged) {
        renderState.settings = updatedSettings;
    }

    const uint64_t coreHash = ComputeCoreVisualHash(renderState, nowMs);
    const uint64_t fullHash = Fnv1aMix(coreHash, static_cast<uint64_t>(hoverId_));

    const bool urgentChange = forceRedraw_ || (coreHash != lastCoreVisualHash_);
    const bool hoverOnlyChange = (!urgentChange && fullHash != lastFullVisualHash_);
    const bool throttleElapsed = (nowMs >= lastRenderTickMs_ + kHoverRedrawThrottleMs);

    if (urgentChange || (hoverOnlyChange && throttleElapsed)) {
        if (RenderAndUploadPanel(renderState, nowMs)) {
            lastCoreVisualHash_ = coreHash;
            lastFullVisualHash_ = fullHash;
            lastRenderTickMs_ = nowMs;
            forceRedraw_ = false;
        }
    }
}

}  // namespace scf::app
