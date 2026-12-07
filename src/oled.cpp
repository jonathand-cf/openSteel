#include "oled.h"

#include <hidsdi.h>
#include <objbase.h>

#include <algorithm>
#include <exception>
#include <vector>

#include "log.h"

namespace {

constexpr uint8_t kDrawCommand = 0x93;
constexpr uint8_t kReturnCommand = 0x95;
constexpr int kHeaderSize = 6;          // [id] 93 [x] [y] [width] [height]
constexpr int kMaxRegionWidth = 64;     // Wider regions are split, as the device expects.
constexpr int kSendAttempts = 3;
constexpr ULONGLONG kFullRedrawMs = 5000;  // Also repairs anything the device drew in between.
// Right after taking over, the device may still finish drawing its own screen over the first frames,
// so whole frames are sent at short intervals for a while.
constexpr ULONGLONG kTakeoverMs = 2000;
constexpr DWORD kTakeoverFrameMs = 100;
constexpr int kFailuresBeforeBackoff = 5;
constexpr DWORD kBackoffMs = 2000;
constexpr DWORD kStopTimeoutMs = 5000;
// A frame in flight takes up to two reports of about 30 ms each before the hand-back.
constexpr DWORD kHandBackTimeoutMs = 250;
// The GameDAC redraws its interface after the hand-back; commands sooner may not show on it.
constexpr DWORD kHandBackSettleMs = 20;
// A report usually takes about 30 ms; slower ones and failures are logged, up to this many per takeover.
constexpr ULONGLONG kSlowReportMs = 150;
constexpr int kReportsLogged = 10;
constexpr uint8_t kBadgeShown = 0x01;
constexpr int kBadgeCornerShift = 2;
constexpr int kBadgeBlinkShift = 4;
constexpr int kBadgeMargin = 1;
constexpr ULONGLONG kBadgeShiftMs = 30000;
// Half periods, as the headset's LED blinks: slowly while Bluetooth waits for a device, fast while it pairs.
constexpr ULONGLONG kBadgeSlowBlinkMs = 1000;
constexpr ULONGLONG kBadgeFastBlinkMs = 250;
// The Bluetooth rune, 5 x 9 pixels.
constexpr const char* kBluetoothRune[] = {"..#..", "..##.", "#.#.#", ".###.", "..#..",
                                          ".###.", "#.#.#", "..##.", "..#.."};

}  // namespace

// ---------------------------------------------------------------------------
// Arctis Pro Wireless (PID 0x1290) 0xD2 OLED writer configuration & encoder.
// Keep these constants easy to tune during physical hardware verification.
// ---------------------------------------------------------------------------
namespace pro_wireless_oled {

enum class BitOrder : uint8_t {
    LsbTop,  // Bit 0 = top pixel in each 8-pixel vertical byte (SSD1306 / SH1106 standard).
    MsbTop,  // Bit 7 = top pixel in each 8-pixel vertical byte.
};

enum class Transport : uint8_t {
    Auto = 0,         // Feature report if featureLength fits, else SetOutputReport (with WriteFile fallback).
    Feature,          // HidD_SetFeature (USB HID SET_REPORT, Feature)
    SetOutputReport,  // HidD_SetOutputReport (USB HID SET_REPORT, Output)
    WriteFile,        // WriteFile (Output report)
};

constexpr uint8_t kCommand = 0xD2;
constexpr uint8_t kDelimiter = 0xAA;
constexpr int OLED_WIDTH = 128;        // Target width in columns (e.g. 128, 132, or 140).
constexpr int OLED_HEIGHT = 64;        // Target height in pixels (multiple of 8).
constexpr int HEADER_BYTES = 2;        // Bytes after report ID before pixel data: [0xD2, 0xAA, ...].
constexpr BitOrder BIT_ORDER = BitOrder::LsbTop;
constexpr bool CENTER_HORIZONTAL = true;  // Center 128px source in wider OLED_WIDTH; false = left-align.
constexpr bool INVERT_PIXELS = false;     // Flip lit/unlit polarity if hardware renders inverted.
constexpr bool BLANK_ON_RETURN = false;   // Do not overwrite the OLED black on exit; let base station restore.
constexpr DWORD MIN_FRAME_INTERVAL_MS = 200;  // Cap at ~5 FPS so rapid animations never flood the 0x1290 MCU.
constexpr DWORD KEEP_ALIVE_MS = 5000;     // Max interval between frames while active (0 = default redraw only).
constexpr Transport TRANSPORT = Transport::Auto;
constexpr USHORT kMinReportLength = 1024;  // Native 0x1290 feature report is 1025 bytes (reportId 0x00 + 1024).

static_assert(OLED_WIDTH >= kOledWidth, "OLED_WIDTH must be at least 128");
static_assert(OLED_HEIGHT >= kOledHeight && (OLED_HEIGHT % 8) == 0, "OLED_HEIGHT must be a multiple of 8 >= 64");
static_assert(HEADER_BYTES >= 2, "HEADER_BYTES must hold at least [0xD2, 0xAA]");

const char* TransportName(Transport transport) {
    switch (transport) {
    case Transport::Feature: return "HidD_SetFeature";
    case Transport::SetOutputReport: return "HidD_SetOutputReport";
    case Transport::WriteFile: return "WriteFile";
    case Transport::Auto: break;
    }
    return "Auto";
}

// Packs OpenChatMix's 128x64 row-major OledBitmap into 0xD2 vertical-byte horizontal bands:
// each byte holds 8 vertical pixels in a column; bytes advance left-to-right across OLED_WIDTH for rows 0-7,
// then rows 8-15, and so on. Unused columns and trailing report bytes stay zero-padded.
void EncodeFrame(const OledBitmap& frame, uint8_t reportId, std::vector<uint8_t>& report) {
    std::fill(report.begin(), report.end(), uint8_t{0});
    if (report.size() < static_cast<size_t>(1 + HEADER_BYTES)) {
        return;
    }
    report[0] = reportId;
    report[1] = kCommand;
    report[2] = kDelimiter;

    const int pages = OLED_HEIGHT / 8;
    const int xOffset = CENTER_HORIZONTAL ? (OLED_WIDTH - kOledWidth) / 2 : 0;
    const size_t dataStart = static_cast<size_t>(1 + HEADER_BYTES);

    for (int page = 0; page < pages; ++page) {
        for (int col = 0; col < OLED_WIDTH; ++col) {
            const size_t dst = dataStart + static_cast<size_t>(page * OLED_WIDTH + col);
            if (dst >= report.size()) {
                break;
            }
            const int srcX = col - xOffset;
            uint8_t packed = 0;
            if (srcX >= 0 && srcX < kOledWidth) {
                for (int bit = 0; bit < 8; ++bit) {
                    const int srcY = page * 8 + bit;
                    const bool lit = srcY < kOledHeight && frame.Get(srcX, srcY);
                    if (lit != INVERT_PIXELS) {
                        packed |= BIT_ORDER == BitOrder::LsbTop ? static_cast<uint8_t>(1u << bit)
                                                                : static_cast<uint8_t>(0x80u >> bit);
                    }
                }
            } else if (INVERT_PIXELS) {
                packed = 0xFF;
            }
            report[dst] = packed;
        }
    }
}

}  // namespace pro_wireless_oled

OledDisplay::~OledDisplay() {
    Close();
}

bool OledDisplay::Open(const DisplayCollection& collection) {
    Close();
    USHORT proReportLength = 0;
    uint8_t proTransport = 0;
    bool proTransportAuto = false;

    if (collection.protocol == OledProtocol::ProWirelessD2) {
        using namespace pro_wireless_oled;
        Transport chosen = TRANSPORT;
        if (chosen == Transport::Auto) {
            if (collection.featureLength >= kMinReportLength) {
                chosen = Transport::Feature;
                proReportLength = collection.featureLength;
            } else if (collection.outputLength >= kMinReportLength) {
                chosen = Transport::SetOutputReport;
                proReportLength = collection.outputLength;
                proTransportAuto = true;
            }
        } else if (chosen == Transport::Feature) {
            if (collection.featureLength >= kMinReportLength) {
                proReportLength = collection.featureLength;
            }
        } else {
            if (collection.outputLength >= kMinReportLength) {
                proReportLength = collection.outputLength;
            }
        }
        if (proReportLength < kMinReportLength) {
            Log("display (0xD2): unsupported report sizes on interface %d usage %04x:%04x (feature %u, out %u, need >= %u)",
                collection.interfaceNumber, collection.usagePage, collection.usage, collection.featureLength,
                collection.outputLength, kMinReportLength);
            return false;
        }
        proTransport = static_cast<uint8_t>(chosen);
        const int payloadBytes = std::max(0, static_cast<int>(proReportLength) - (1 + HEADER_BYTES));
        Log("display (0xD2): opening interface %d usage %04x:%04x via %s (report %u bytes, payload %d bytes, reportId 0x%02x, %dx%d, hdr %d)",
            collection.interfaceNumber, collection.usagePage, collection.usage, TransportName(chosen), proReportLength,
            payloadBytes, collection.reportId, OLED_WIDTH, OLED_HEIGHT, HEADER_BYTES);
    } else {
        // One report must hold at least a 64x64 block, which also sets the frame rate (two reports per frame).
        constexpr int kMinFeatureLength = kHeaderSize + kMaxRegionWidth * kOledHeight / 8;
        if (collection.featureLength < kMinFeatureLength || collection.outputLength < 2) {
            Log("display: unsupported report sizes (feature %u, out %u)", collection.featureLength,
                collection.outputLength);
            return false;
        }
    }

    handle_ = CreateFileW(collection.path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
        Log("display: open failed on interface %d, error %lu", collection.interfaceNumber, GetLastError());
        return false;
    }
    protocol_ = collection.protocol;
    featureLength_ = collection.featureLength;
    outputLength_ = collection.outputLength;
    reportId_ = collection.reportId;
    interfaceNumber_ = collection.interfaceNumber;
    usagePage_ = collection.usagePage;
    usage_ = collection.usage;
    proWirelessReportLength_ = proReportLength;
    proWirelessTransport_ = proTransport;
    proWirelessTransportAuto_ = proTransportAuto;
    stop_ = false;
    playing_ = false;
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    released_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    thread_ = wake_ && released_ ? CreateThread(nullptr, 0, ThreadProc, this, 0, nullptr) : nullptr;
    if (!thread_) {
        Log("display: thread start failed, error %lu", GetLastError());
        Close();
        return false;
    }
    return true;
}

void OledDisplay::Close() {
    if (thread_) {
        stop_ = true;
        SetEvent(wake_);
        if (WaitForSingleObject(thread_, kStopTimeoutMs) != WAIT_OBJECT_0) {
            // The thread still uses the handles; leaking them is safer than closing them under it.
            Log("display: thread did not stop");
            thread_ = nullptr;
            wake_ = nullptr;
            released_ = nullptr;
            handle_ = INVALID_HANDLE_VALUE;
        } else {
            CloseHandle(thread_);
            thread_ = nullptr;
        }
    }
    if (wake_) {
        CloseHandle(wake_);
        wake_ = nullptr;
    }
    if (released_) {
        CloseHandle(released_);
        released_ = nullptr;
    }
    if (handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
    protocol_ = OledProtocol::NovaPro;
    featureLength_ = 0;
    outputLength_ = 0;
    reportId_ = 0;
    interfaceNumber_ = -1;
    usagePage_ = 0;
    usage_ = 0;
    proWirelessReportLength_ = 0;
    proWirelessTransport_ = 0;
    proWirelessTransportAuto_ = false;
    playing_ = false;
    overlaid_ = false;
    AcquireSRWLockExclusive(&lock_);
    requested_.reset();
    overlay_.reset();
    ReleaseSRWLockExclusive(&lock_);
}

void OledDisplay::Play(std::shared_ptr<IdleAnimation> animation) {
    if (!thread_ || !animation) {
        return;
    }
    AcquireSRWLockExclusive(&lock_);
    requested_ = std::move(animation);
    ReleaseSRWLockExclusive(&lock_);
    playing_ = true;
    SetEvent(wake_);
}

void OledDisplay::Hold(bool hold) {
    if (holding_.exchange(hold) != hold && wake_) {
        SetEvent(wake_);
    }
}

void OledDisplay::SetBluetoothIcon(bool shown, OledBlink blink, OledCorner corner) {
    const uint8_t badge = shown ? static_cast<uint8_t>(kBadgeShown | (static_cast<uint8_t>(corner) << kBadgeCornerShift) |
                                                       (static_cast<uint8_t>(blink) << kBadgeBlinkShift))
                                : 0;
    if (badge_.exchange(badge) != badge && wake_) {
        SetEvent(wake_);
    }
}

void OledDisplay::SetOverlay(std::shared_ptr<IdleAnimation> overlay) {
    AcquireSRWLockExclusive(&lock_);
    overlaid_ = overlay != nullptr;
    overlay_ = std::move(overlay);
    ReleaseSRWLockExclusive(&lock_);
    if (wake_) {
        SetEvent(wake_);
    }
}

void OledDisplay::Pause() {
    if (playing_.exchange(false) && wake_) {
        SetEvent(wake_);
        // An add-on's screen keeps the display until it ends.
        if (!overlaid_) {
            WaitForSingleObject(released_, kHandBackTimeoutMs);
        }
    }
}

DWORD WINAPI OledDisplay::ThreadProc(void* self) {
    static_cast<OledDisplay*>(self)->Run();
    return 0;
}

void OledDisplay::Run() {
    // WIC image decoding in IdleAnimation::Load needs COM.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::shared_ptr<IdleAnimation> current;
    bool loaded = false;
    bool started = false;  // The current animation runs since `start`.
    bool drawn = false;    // The display shows our frames instead of the device interface.
    bool shownValid = false;
    bool failureLogged = false;
    int failures = 0;
    ULONGLONG start = 0;
    ULONGLONG resumed = 0;  // Drawing went on after a hold; the device may have its screen back by then.
    bool held = false;
    ULONGLONG lastFull = 0;
    ULONGLONG lastProWirelessSend = 0;
    // Frames live on the heap; together they would take 16 KB of the thread's stack.
    const auto shown = std::make_unique<OledBitmap>();
    const auto frame = std::make_unique<OledBitmap>();
    DWORD wait = INFINITE;

    for (;;) {
        WaitForSingleObject(wake_, wait);
        if (stop_) {
            break;
        }
        if (!playing_ && !overlaid_) {
            if (drawn) {
                ReturnToDevice();
                drawn = false;
                Sleep(kHandBackSettleMs);
            }
            SetEvent(released_);
            shownValid = false;
            started = false;
            wait = INFINITE;
            continue;
        }

        if (holding_ && !overlaid_) {
            // Whatever is on the display stays; the next frame is sent whole.
            held = true;
            shownValid = false;
            wait = INFINITE;
            continue;
        }

        AcquireSRWLockShared(&lock_);
        const bool overlay = overlay_ != nullptr;
        std::shared_ptr<IdleAnimation> requested = overlay ? overlay_ : requested_;
        ReleaseSRWLockShared(&lock_);
        if (requested != current) {
            current = std::move(requested);
            loaded = false;
            started = false;
        }
        if (!current) {
            wait = INFINITE;
            continue;
        }
        if (!loaded) {
            // Decoding a large GIF can take a while; it must not slow down the rest of the PC, and a
            // file that needs more memory than there is only fails to load.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            bool ok = false;
            try {
                ok = current->Load(stop_);
            } catch (const std::exception&) {
                Log("display: out of memory while loading the animation");
            }
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            if (!ok) {
                if (!stop_) {
                    Log("display: animation could not be loaded");
                }
                // Stays idle until another animation is requested.
                wait = INFINITE;
                continue;
            }
            loaded = true;
        }
        if (!started) {
            start = GetTickCount64();
            started = true;
            failures = 0;
        }

        const ULONGLONG frameStart = GetTickCount64();
        frame->Clear();
        DWORD delay = current->Render(frameStart - start, *frame);
        if (const uint8_t badge = badge_.load(); badge != 0 && !overlay) {
            delay = std::min(delay, DrawBadge(*frame, badge, frameStart));
        }
        if (held) {
            // SteelSeries GG may have given the display back to the device meanwhile: a takeover again.
            held = false;
            resumed = frameStart;
        }
        const bool proWireless = protocol_ == OledProtocol::ProWirelessD2;
        const bool takeover = !proWireless && (frameStart - start < kTakeoverMs || frameStart - resumed < kTakeoverMs);
        const ULONGLONG fullInterval =
            proWireless && pro_wireless_oled::KEEP_ALIVE_MS > 0
                ? static_cast<ULONGLONG>(pro_wireless_oled::KEEP_ALIVE_MS)
                : kFullRedrawMs;
        const bool full = !shownValid || takeover || frameStart - lastFull >= fullInterval;
        // Pause() may have been called while the frame was rendered.
        if (!playing_ && !overlaid_) {
            SetEvent(wake_);
            continue;
        }
        const bool frameChanged = full || *frame != *shown;
        if (proWireless && frameChanged && pro_wireless_oled::MIN_FRAME_INTERVAL_MS > 0 && lastProWirelessSend != 0 &&
            frameStart - lastProWirelessSend < pro_wireless_oled::MIN_FRAME_INTERVAL_MS) {
            wait = static_cast<DWORD>(pro_wireless_oled::MIN_FRAME_INTERVAL_MS - (frameStart - lastProWirelessSend));
            continue;
        }
        if (!drawn) {
            ResetEvent(released_);
            stats_ = {};
            stats_.since = frameStart;
        }
        drawn = true;
        bool interrupted = false;
        if (Draw(*frame, full ? nullptr : shown.get(), interrupted)) {
            if (interrupted) {
                // Part of the frame is on the display, so the next one is sent whole.
                shownValid = false;
                wait = 0;
                continue;
            }
            if (proWireless && frameChanged) {
                lastProWirelessSend = GetTickCount64();
            }
            *shown = *frame;
            shownValid = true;
            failures = 0;
            if (full) {
                lastFull = frameStart;
            }
            if (failureLogged) {
                Log("display: drawing recovered");
                failureLogged = false;
            }
        } else {
            shownValid = false;
            if (++failures >= kFailuresBeforeBackoff) {
                if (!failureLogged) {
                    Log("display: drawing failed, error %lu", GetLastError());
                    failureLogged = true;
                }
                wait = kBackoffMs;
                continue;
            }
        }
        const ULONGLONG spent = GetTickCount64() - frameStart;
        DWORD next = takeover ? std::min(delay, kTakeoverFrameMs) : delay;
        if (proWireless) {
            if constexpr (pro_wireless_oled::MIN_FRAME_INTERVAL_MS > 0) {
                next = std::max(next, pro_wireless_oled::MIN_FRAME_INTERVAL_MS);
            }
            if constexpr (pro_wireless_oled::KEEP_ALIVE_MS > 0) {
                next = std::min(next, pro_wireless_oled::KEEP_ALIVE_MS);
            }
        }
        wait = next > spent ? static_cast<DWORD>(next - spent) : 0;
    }

    if (drawn) {
        ReturnToDevice();
    }
    SetEvent(released_);
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
}

bool OledDisplay::Draw(const OledBitmap& frame, const OledBitmap* shown, bool& interrupted) {
    if (protocol_ == OledProtocol::ProWirelessD2) {
        return DrawProWireless(frame, shown, interrupted);
    }
    // Only the bounding box of the changed pixels is sent: every report takes the device about
    // 30 ms regardless of its size.
    int left = 0;
    int top = 0;
    int right = kOledWidth;  // Exclusive.
    int bottom = kOledHeight;
    if (shown) {
        left = kOledWidth;
        top = kOledHeight;
        right = 0;
        bottom = 0;
        for (int y = 0; y < kOledHeight; ++y) {
            for (int x = 0; x < kOledWidth; ++x) {
                if (frame.pixels[y * kOledWidth + x] != shown->pixels[y * kOledWidth + x]) {
                    left = std::min(left, x);
                    right = std::max(right, x + 1);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y + 1);
                }
            }
        }
        if (right == 0) {
            return true;
        }
    }
    // Columns are sent in whole bytes, so regions start and end on multiples of 8 rows.
    top &= ~7;
    bottom = (bottom + 7) & ~7;
    const int height = bottom - top;
    const int bitsPerReport = (featureLength_ - kHeaderSize) * 8;
    const int maxWidth = std::min(kMaxRegionWidth, bitsPerReport / height);
    for (int x = left; x < right; x += maxWidth) {
        if (holding_ && !overlaid_) {
            interrupted = true;
            return true;
        }
        if (!SendRegion(frame, x, top, std::min(maxWidth, right - x), height)) {
            return false;
        }
    }
    return true;
}

bool OledDisplay::SendRegion(const OledBitmap& frame, int left, int top, int width, int height) {
    std::vector<uint8_t> report(featureLength_, 0);
    report[0] = reportId_;
    report[1] = kDrawCommand;
    report[2] = static_cast<uint8_t>(left);
    report[3] = static_cast<uint8_t>(top);
    report[4] = static_cast<uint8_t>(width);
    report[5] = static_cast<uint8_t>(height);
    // Column-major: bit (x * height + y) of the payload, least significant bit first.
    for (int x = 0; x < width; ++x) {
        for (int y = 0; y < height; ++y) {
            if (frame.Get(left + x, top + y)) {
                const int bit = x * height + y;
                report[kHeaderSize + bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
            }
        }
    }
    for (int attempt = 1; attempt <= kSendAttempts; ++attempt) {
        const ULONGLONG before = GetTickCount64();
        const bool sent = HidD_SetFeature(handle_, report.data(), featureLength_);
        const DWORD error = sent ? ERROR_SUCCESS : GetLastError();
        const ULONGLONG took = GetTickCount64() - before;
        stats_.slowestMs = std::max(stats_.slowestMs, took);
        if ((!sent || took >= kSlowReportMs) && stats_.logged < kReportsLogged) {
            ++stats_.logged;
            if (sent) {
                Log("display: report took %llu ms", took);
            } else {
                Log("display: report failed after %llu ms, error %lu, attempt %d", took, error, attempt);
            }
        }
        if (sent) {
            ++stats_.reports;
            return true;
        }
        ++stats_.retries;
        if (stop_) {
            break;
        }
        Sleep(10 * attempt * attempt);
    }
    return false;
}

DWORD OledDisplay::DrawBadge(OledBitmap& frame, uint8_t badge, ULONGLONG now) {
    constexpr int kRuneWidth = 5;
    constexpr int kRuneHeight = static_cast<int>(std::size(kBluetoothRune));
    // A black margin keeps the icon readable over the animation.
    constexpr int kBoxWidth = kRuneWidth + 2;
    constexpr int kBoxHeight = kRuneHeight + 2;
    static constexpr int kShifts[][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const int* shift = kShifts[(now / kBadgeShiftMs) % std::size(kShifts)];
    const auto corner = static_cast<OledCorner>((badge >> kBadgeCornerShift) & 0x03);
    const bool right = corner == OledCorner::TopRight || corner == OledCorner::BottomRight;
    const bool bottom = corner == OledCorner::BottomLeft || corner == OledCorner::BottomRight;
    const int left = right ? kOledWidth - kBadgeMargin - kBoxWidth - shift[0] : kBadgeMargin + shift[0];
    const int top = bottom ? kOledHeight - kBadgeMargin - kBoxHeight - shift[1] : kBadgeMargin + shift[1];
    ULONGLONG next = kBadgeShiftMs - now % kBadgeShiftMs;
    const auto blink = static_cast<OledBlink>((badge >> kBadgeBlinkShift) & 0x03);
    if (blink != OledBlink::None) {
        const ULONGLONG half = blink == OledBlink::Fast ? kBadgeFastBlinkMs : kBadgeSlowBlinkMs;
        next = std::min(next, half - now % half);
        if ((now / half) % 2) {
            return static_cast<DWORD>(next);
        }
    }
    for (int y = 0; y < kBoxHeight; ++y) {
        for (int x = 0; x < kBoxWidth; ++x) {
            frame.Set(left + x, top + y, false);
        }
    }
    for (int y = 0; y < kRuneHeight; ++y) {
        for (int x = 0; x < kRuneWidth; ++x) {
            if (kBluetoothRune[y][x] == '#') {
                frame.Set(left + 1 + x, top + 1 + y);
            }
        }
    }
    return static_cast<DWORD>(next);
}

bool OledDisplay::ReturnToDevice() {
    if (protocol_ == OledProtocol::ProWirelessD2) {
        return ReturnProWirelessToDevice();
    }
    Log("display: back to the device after %llu ms: %d reports, %d failed, slowest %llu ms",
        GetTickCount64() - stats_.since, stats_.reports, stats_.retries, stats_.slowestMs);
    std::vector<uint8_t> report(outputLength_, 0);
    report[0] = reportId_;
    report[1] = kReturnCommand;
    DWORD written = 0;
    if (!WriteFile(handle_, report.data(), outputLength_, &written, nullptr)) {
        Log("display: return to device failed, error %lu", GetLastError());
        return false;
    }
    return true;
}

bool OledDisplay::DrawProWireless(const OledBitmap& frame, const OledBitmap* shown, bool& interrupted) {
    if (shown && frame == *shown) {
        return true;
    }
    if (holding_ && !overlaid_) {
        interrupted = true;
        return true;
    }
    return SendProWirelessFrame(frame);
}

bool OledDisplay::SendProWirelessReport(std::vector<uint8_t>& report, DWORD& error) {
    using pro_wireless_oled::Transport;
    ProWirelessHidLock hidLock;
    const auto sendWith = [&](Transport transport) -> bool {
        switch (transport) {
        case Transport::Feature:
            return HidD_SetFeature(handle_, report.data(), static_cast<ULONG>(report.size())) != FALSE;
        case Transport::SetOutputReport:
            return HidD_SetOutputReport(handle_, report.data(), static_cast<ULONG>(report.size())) != FALSE;
        case Transport::WriteFile: {
            DWORD written = 0;
            return WriteFile(handle_, report.data(), static_cast<DWORD>(report.size()), &written, nullptr) != FALSE &&
                   written == report.size();
        }
        case Transport::Auto:
            break;
        }
        return false;
    };

    const auto current = static_cast<Transport>(proWirelessTransport_);
    if (sendWith(current)) {
        error = ERROR_SUCCESS;
        return true;
    }
    error = GetLastError();

    // If Auto picked HidD_SetOutputReport and it fails on the first write, test WriteFile as a fallback.
    if (proWirelessTransportAuto_ && current == Transport::SetOutputReport && stats_.reports == 0) {
        Log("display (0xD2): HidD_SetOutputReport failed on interface %d (%zu bytes), error %lu; trying WriteFile",
            interfaceNumber_, report.size(), error);
        if (sendWith(Transport::WriteFile)) {
            proWirelessTransport_ = static_cast<uint8_t>(Transport::WriteFile);
            Log("display (0xD2): WriteFile fallback succeeded (%zu bytes on interface %d)", report.size(),
                interfaceNumber_);
            error = ERROR_SUCCESS;
            return true;
        }
        error = GetLastError();
    }
    return false;
}

bool OledDisplay::SendProWirelessFrame(const OledBitmap& frame) {
    using namespace pro_wireless_oled;
    std::vector<uint8_t> report(proWirelessReportLength_, 0);
    EncodeFrame(frame, reportId_, report);

    for (int attempt = 1; attempt <= kSendAttempts; ++attempt) {
        const ULONGLONG before = GetTickCount64();
        DWORD error = ERROR_SUCCESS;
        const bool sent = SendProWirelessReport(report, error);
        const ULONGLONG took = GetTickCount64() - before;
        stats_.slowestMs = std::max(stats_.slowestMs, took);
        const char* transportName = TransportName(static_cast<Transport>(proWirelessTransport_));

        if (sent) {
            ++stats_.reports;
            if (stats_.reports == 1) {
                Log("display (0xD2): first frame sent via %s (%zu bytes, interface %d, %llu ms)", transportName,
                    report.size(), interfaceNumber_, took);
            } else if (took >= kSlowReportMs && stats_.logged < kReportsLogged) {
                ++stats_.logged;
                Log("display (0xD2): frame took %llu ms via %s (%zu bytes, interface %d)", took, transportName,
                    report.size(), interfaceNumber_);
            }
            return true;
        }
        if (stats_.logged < kReportsLogged) {
            ++stats_.logged;
            Log("display (0xD2): write failed via %s (%zu bytes, interface %d) after %llu ms, error %lu, attempt %d",
                transportName, report.size(), interfaceNumber_, took, error, attempt);
        }
        ++stats_.retries;
        if (stop_) {
            break;
        }
        Sleep(10 * attempt * attempt);
    }
    return false;
}

bool OledDisplay::ReturnProWirelessToDevice() {
    Log("display (0xD2): back to the device after %llu ms: %d frames, %d failed, slowest %llu ms (interface %d)",
        GetTickCount64() - stats_.since, stats_.reports, stats_.retries, stats_.slowestMs, interfaceNumber_);
    if constexpr (!pro_wireless_oled::BLANK_ON_RETURN) {
        return true;
    } else {
        const auto blank = std::make_unique<OledBitmap>();
        if (!SendProWirelessFrame(*blank)) {
            Log("display (0xD2): blank-frame clear failed on interface %d", interfaceNumber_);
            return false;
        }
        return true;
    }
}
