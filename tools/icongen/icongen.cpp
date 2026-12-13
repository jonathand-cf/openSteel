// Renders the openSteel app icon with Direct2D and writes a multi-size .ico (PNG frames)
// plus standalone PNG previews.
//
// Usage: icongen.exe <output directory> [size-strip.png]
// The optional strip shows every icon size on dark and light backgrounds for review.

#include <windows.h>

#include <d2d1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kIconSizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
constexpr UINT kPreviewSizes[] = {256, 512};
constexpr UINT kStripSizes[] = {16, 20, 24, 32, 48, 64, 128};

// Artwork geometry in a 256x256 design space.
constexpr float kCenterX = 128.0f;
constexpr float kTileRadius = 58.0f;
constexpr float kBandTop = 48.0f;
constexpr float kBandLeft = 38.0f;
constexpr float kBandRight = 218.0f;
constexpr float kBandBottom = 166.0f;
constexpr float kBandWidth = 22.0f;
constexpr float kCompactBandWidth = 28.0f;
constexpr float kCupWidth = 58.0f;
constexpr float kCupTop = 118.0f;
constexpr float kCupBottom = 210.0f;
constexpr float kCupRadius = 28.0f;

D2D1_COLOR_F Rgb(uint32_t rgb, float alpha = 1.0f) {
    return {((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, alpha};
}

ComPtr<ID2D1LinearGradientBrush> Gradient(ID2D1RenderTarget* target, D2D1_POINT_2F from, D2D1_POINT_2F to,
                                          D2D1_COLOR_F start, D2D1_COLOR_F end) {
    const D2D1_GRADIENT_STOP stops[] = {{0.0f, start}, {1.0f, end}};
    ComPtr<ID2D1GradientStopCollection> collection;
    target->CreateGradientStopCollection(stops, 2, &collection);
    ComPtr<ID2D1LinearGradientBrush> brush;
    target->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to), collection.Get(), &brush);
    return brush;
}

// A deep glass tile, a bright headset and warm/cool Game/Chat ear cups.
// A small balance control makes the icon read as an audio mixer rather than generic headphones.
void DrawLegacyIcon(ID2D1Factory* factory, ID2D1RenderTarget* target, UINT size, D2D1_POINT_2F origin) {
    const float scale = size / 256.0f;
    target->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(origin.x, origin.y));
    const bool compact = size <= 24;

    auto tile = Gradient(target, {38.0f, 18.0f}, {218.0f, 238.0f}, Rgb(0x28364C), Rgb(0x090D14));
    target->FillRoundedRectangle(D2D1::RoundedRect({0.0f, 0.0f, 256.0f, 256.0f}, kTileRadius, kTileRadius),
                                 tile.Get());

    ComPtr<ID2D1SolidColorBrush> tileBorder;
    target->CreateSolidColorBrush(Rgb(0xA7C5E8, 0.20f), &tileBorder);
    target->DrawRoundedRectangle(D2D1::RoundedRect({4.0f, 4.0f, 252.0f, 252.0f}, kTileRadius - 4.0f, kTileRadius - 4.0f),
                                 tileBorder.Get(), 3.0f);

    // Soft reflected light across the glass, kept subtle so the mark remains legible at small sizes.
    auto sheen = Gradient(target, {0.0f, 18.0f}, {0.0f, 138.0f}, Rgb(0xFFFFFF, 0.11f), Rgb(0xFFFFFF, 0.0f));
    target->FillRoundedRectangle(D2D1::RoundedRect({12.0f, 12.0f, 244.0f, 138.0f}, 46.0f, 46.0f), sheen.Get());

    // A continuous modern headband, with a thicker compact treatment for tiny Windows icons.
    ComPtr<ID2D1PathGeometry> band;
    factory->CreatePathGeometry(&band);
    ComPtr<ID2D1GeometrySink> sink;
    band->Open(&sink);
    sink->BeginFigure({kBandLeft + 18.0f, kBandBottom}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine({kBandLeft + 18.0f, 116.0f});
    sink->AddArc(D2D1::ArcSegment({kBandRight - 18.0f, 116.0f}, {90.0f, 68.0f}, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine({kBandRight - 18.0f, kBandBottom});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    ComPtr<ID2D1StrokeStyle> round;
    factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                           D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                               nullptr, 0, &round);
    ComPtr<ID2D1SolidColorBrush> pearlShadow;
    target->CreateSolidColorBrush(Rgb(0x5D6A7A), &pearlShadow);
    target->DrawGeometry(band.Get(), pearlShadow.Get(), compact ? kCompactBandWidth + 5.0f : kBandWidth + 5.0f,
                         round.Get());
    ComPtr<ID2D1SolidColorBrush> pearl;
    target->CreateSolidColorBrush(Rgb(0xF5F8FC), &pearl);
    target->DrawGeometry(band.Get(), pearl.Get(), compact ? kCompactBandWidth : kBandWidth, round.Get());

    const float leftX = kBandLeft + 18.0f;
    const float rightX = kBandRight - 18.0f;
    const D2D1_RECT_F leftCup{leftX - kCupWidth / 2.0f, kCupTop, leftX + kCupWidth / 2.0f, kCupBottom};
    const D2D1_RECT_F rightCup{rightX - kCupWidth / 2.0f, kCupTop, rightX + kCupWidth / 2.0f, kCupBottom};
    auto game = Gradient(target, {leftCup.left, kCupTop}, {leftCup.right, kCupBottom}, Rgb(0xFFC18A), Rgb(0xFF7417));
    auto chat = Gradient(target, {rightCup.left, kCupTop}, {rightCup.right, kCupBottom}, Rgb(0xA7D8FF), Rgb(0x3978FF));

    ComPtr<ID2D1SolidColorBrush> cupShadow;
    target->CreateSolidColorBrush(Rgb(0x000000, 0.42f), &cupShadow);
    target->FillRoundedRectangle(D2D1::RoundedRect(
                                     {leftCup.left + 3.0f, leftCup.top + 7.0f, leftCup.right + 3.0f, leftCup.bottom + 7.0f},
                                     kCupRadius, kCupRadius),
                                 cupShadow.Get());
    target->FillRoundedRectangle(D2D1::RoundedRect(
                                     {rightCup.left + 3.0f, rightCup.top + 7.0f, rightCup.right + 3.0f, rightCup.bottom + 7.0f},
                                     kCupRadius, kCupRadius),
                                 cupShadow.Get());
    target->FillRoundedRectangle(D2D1::RoundedRect(leftCup, kCupRadius, kCupRadius), game.Get());
    target->FillRoundedRectangle(D2D1::RoundedRect(rightCup, kCupRadius, kCupRadius), chat.Get());

    // Inner highlights give the cups depth without compromising the flat icon silhouette.
    ComPtr<ID2D1SolidColorBrush> cupHighlight;
    target->CreateSolidColorBrush(Rgb(0xFFFFFF, 0.24f), &cupHighlight);
    target->DrawRoundedRectangle(D2D1::RoundedRect(
                                     {leftCup.left + 7.0f, leftCup.top + 7.0f, leftCup.right - 7.0f, leftCup.bottom - 7.0f},
                                     kCupRadius - 7.0f, kCupRadius - 7.0f),
                                 cupHighlight.Get(), 3.0f);
    target->DrawRoundedRectangle(D2D1::RoundedRect(
                                     {rightCup.left + 7.0f, rightCup.top + 7.0f, rightCup.right - 7.0f, rightCup.bottom - 7.0f},
                                     kCupRadius - 7.0f, kCupRadius - 7.0f),
                                 cupHighlight.Get(), 3.0f);

    if (size >= 48) {
        const float sliderY = 164.0f;
        ComPtr<ID2D1SolidColorBrush> trackShadow;
        target->CreateSolidColorBrush(Rgb(0x000000, 0.35f), &trackShadow);
        target->FillRoundedRectangle(
            D2D1::RoundedRect({kCenterX - 42.0f, sliderY - 5.0f, kCenterX + 42.0f, sliderY + 5.0f}, 5.0f, 5.0f),
            trackShadow.Get());
        auto balance = Gradient(target, {kCenterX - 42.0f, sliderY}, {kCenterX + 42.0f, sliderY},
                                 Rgb(0xFF9B52), Rgb(0x82C2FF));
        target->FillRoundedRectangle(
            D2D1::RoundedRect({kCenterX - 42.0f, sliderY - 4.0f, kCenterX + 42.0f, sliderY + 4.0f}, 4.0f, 4.0f),
            balance.Get());
        target->FillEllipse(D2D1::Ellipse({kCenterX + 8.0f, sliderY}, 10.0f, 10.0f), pearl.Get());
        ComPtr<ID2D1SolidColorBrush> knob;
        target->CreateSolidColorBrush(Rgb(0x1A2433), &knob);
        target->FillEllipse(D2D1::Ellipse({kCenterX + 8.0f, sliderY}, 4.0f, 4.0f), knob.Get());
    }
}

void DrawIcon(ID2D1Factory* factory, ID2D1RenderTarget* target, UINT size, D2D1_POINT_2F origin) {
    const float scale = size / 256.0f;
    target->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(origin.x, origin.y));

    ComPtr<ID2D1SolidColorBrush> tile;
    ComPtr<ID2D1SolidColorBrush> headset;
    target->CreateSolidColorBrush(Rgb(0xF95A38), &tile);
    target->CreateSolidColorBrush(Rgb(0xFBF4E6), &headset);
    target->FillRoundedRectangle(D2D1::RoundedRect({0.0f, 0.0f, 256.0f, 256.0f}, 19.0f, 19.0f), tile.Get());

    ComPtr<ID2D1StrokeStyle> round;
    factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                           D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                               nullptr, 0, &round);
    const float stroke = size <= 24 ? 9.0f : 8.0f;

    ComPtr<ID2D1PathGeometry> band;
    ComPtr<ID2D1GeometrySink> sink;
    factory->CreatePathGeometry(&band);
    band->Open(&sink);
    sink->BeginFigure({38.0f, 184.0f}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine({38.0f, 122.0f});
    sink->AddBezier(D2D1::BezierSegment({38.0f, 71.0f}, {78.0f, 30.0f}, {128.0f, 30.0f}));
    sink->AddBezier(D2D1::BezierSegment({178.0f, 30.0f}, {218.0f, 71.0f}, {218.0f, 122.0f}));
    sink->AddLine({218.0f, 184.0f});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    target->DrawGeometry(band.Get(), headset.Get(), stroke, round.Get());

    ComPtr<ID2D1PathGeometry> innerBand;
    factory->CreatePathGeometry(&innerBand);
    innerBand->Open(&sink);
    sink->BeginFigure({80.0f, 66.0f}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddBezier(D2D1::BezierSegment({103.0f, 46.0f}, {153.0f, 46.0f}, {176.0f, 66.0f}));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    target->DrawGeometry(innerBand.Get(), headset.Get(), size <= 24 ? 8.0f : 7.0f, round.Get());

    ComPtr<ID2D1PathGeometry> sides;
    factory->CreatePathGeometry(&sides);
    sides->Open(&sink);
    sink->BeginFigure({63.0f, 151.0f}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddBezier(D2D1::BezierSegment({55.0f, 157.0f}, {53.0f, 164.0f}, {53.0f, 171.0f}));
    sink->AddLine({53.0f, 188.0f});
    sink->AddBezier(D2D1::BezierSegment({53.0f, 196.0f}, {56.0f, 202.0f}, {63.0f, 207.0f}));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->BeginFigure({193.0f, 151.0f}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddBezier(D2D1::BezierSegment({201.0f, 157.0f}, {203.0f, 164.0f}, {203.0f, 171.0f}));
    sink->AddLine({203.0f, 188.0f});
    sink->AddBezier(D2D1::BezierSegment({203.0f, 196.0f}, {200.0f, 202.0f}, {193.0f, 207.0f}));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    target->DrawGeometry(sides.Get(), headset.Get(), size <= 24 ? 8.0f : 7.0f, round.Get());

    target->FillRoundedRectangle(D2D1::RoundedRect({64.0f, 149.0f, 94.0f, 230.0f}, 9.0f, 9.0f), headset.Get());
    target->FillRoundedRectangle(D2D1::RoundedRect({162.0f, 149.0f, 192.0f, 230.0f}, 9.0f, 9.0f), headset.Get());
}

ComPtr<ID2D1RenderTarget> CreateTarget(ID2D1Factory* factory, IWICBitmap* bitmap) {
    ComPtr<ID2D1RenderTarget> target;
    const auto properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    factory->CreateWicBitmapRenderTarget(bitmap, properties, &target);
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    return target;
}

std::vector<BYTE> EncodePng(IWICImagingFactory* wic, IWICBitmap* bitmap) {
    UINT width = 0;
    UINT height = 0;
    bitmap->GetSize(&width, &height);

    // PNG frames in icons carry straight (non-premultiplied) alpha.
    ComPtr<IWICFormatConverter> converter;
    wic->CreateFormatConverter(&converter);
    converter->Initialize(bitmap, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                          WICBitmapPaletteTypeCustom);

    ComPtr<IStream> stream;
    CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    ComPtr<IWICBitmapEncoder> encoder;
    wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    encoder->CreateNewFrame(&frame, nullptr);
    frame->Initialize(nullptr);
    frame->SetSize(width, height);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&format);
    frame->WriteSource(converter.Get(), nullptr);
    frame->Commit();
    encoder->Commit();

    STATSTG stat{};
    stream->Stat(&stat, STATFLAG_NONAME);
    std::vector<BYTE> bytes(static_cast<size_t>(stat.cbSize.QuadPart));
    const LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG read = 0;
    stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read);
    return bytes;
}

std::vector<BYTE> RenderIconPng(ID2D1Factory* factory, IWICImagingFactory* wic, UINT size) {
    ComPtr<IWICBitmap> bitmap;
    wic->CreateBitmap(size, size, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap);
    ComPtr<ID2D1RenderTarget> target = CreateTarget(factory, bitmap.Get());
    target->BeginDraw();
    target->Clear({0.0f, 0.0f, 0.0f, 0.0f});
    DrawIcon(factory, target.Get(), size, {0.0f, 0.0f});
    target->EndDraw();
    return EncodePng(wic, bitmap.Get());
}

std::vector<BYTE> RenderStripPng(ID2D1Factory* factory, IWICImagingFactory* wic) {
    constexpr UINT kGap = 24;
    constexpr UINT kRowHeight = 128 + 2 * kGap;
    UINT width = kGap;
    for (const UINT size : kStripSizes) {
        width += size + kGap;
    }
    ComPtr<IWICBitmap> bitmap;
    wic->CreateBitmap(width, 2 * kRowHeight, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap);
    ComPtr<ID2D1RenderTarget> target = CreateTarget(factory, bitmap.Get());
    target->BeginDraw();
    const D2D1_COLOR_F backgrounds[] = {Rgb(0x202020), Rgb(0xF3F3F3)};
    for (UINT row = 0; row < 2; ++row) {
        ComPtr<ID2D1SolidColorBrush> background;
        target->CreateSolidColorBrush(backgrounds[row], &background);
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->FillRectangle({0.0f, static_cast<float>(row * kRowHeight), static_cast<float>(width),
                               static_cast<float>((row + 1) * kRowHeight)},
                              background.Get());
        float x = kGap;
        for (const UINT size : kStripSizes) {
            const float y = static_cast<float>(row * kRowHeight + kGap + (128 - size) / 2);
            DrawIcon(factory, target.Get(), size, {x, y});
            x += size + kGap;
        }
    }
    target->EndDraw();
    return EncodePng(wic, bitmap.Get());
}

bool WriteFileBytes(const std::wstring& path, const std::vector<BYTE>& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(file);
    return ok && written == bytes.size();
}

#pragma pack(push, 1)
struct IconDir {
    WORD reserved;
    WORD type;
    WORD count;
};
struct IconDirEntry {
    BYTE width;
    BYTE height;
    BYTE colorCount;
    BYTE reserved;
    WORD planes;
    WORD bitCount;
    DWORD bytesInRes;
    DWORD imageOffset;
};
#pragma pack(pop)

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::fwprintf(stderr, L"usage: icongen <output directory> [size-strip.png]\n");
        return 2;
    }
    const std::wstring directory = argv[1];
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<ID2D1Factory> factory;
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
        ComPtr<IWICImagingFactory> wic;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        std::vector<std::vector<BYTE>> frames;
        for (const UINT size : kIconSizes) {
            frames.push_back(RenderIconPng(factory.Get(), wic.Get(), size));
        }
        std::vector<BYTE> icon(sizeof(IconDir) + frames.size() * sizeof(IconDirEntry));
        auto* header = reinterpret_cast<IconDir*>(icon.data());
        *header = {0, 1, static_cast<WORD>(frames.size())};
        DWORD offset = static_cast<DWORD>(icon.size());
        for (size_t i = 0; i < frames.size(); ++i) {
            auto* entry = reinterpret_cast<IconDirEntry*>(icon.data() + sizeof(IconDir) + i * sizeof(IconDirEntry));
            const UINT size = kIconSizes[i];
            // A dimension of 0 means 256 pixels.
            *entry = {static_cast<BYTE>(size >= 256 ? 0 : size), static_cast<BYTE>(size >= 256 ? 0 : size), 0, 0, 1, 32,
                      static_cast<DWORD>(frames[i].size()), offset};
            offset += static_cast<DWORD>(frames[i].size());
        }
        for (const auto& frame : frames) {
            icon.insert(icon.end(), frame.begin(), frame.end());
        }
        if (!WriteFileBytes(directory + L"\\openSteel.ico", icon)) {
            std::fwprintf(stderr, L"cannot write icon\n");
            return 1;
        }
        for (const UINT size : kPreviewSizes) {
            WriteFileBytes(directory + L"\\openSteel-" + std::to_wstring(size) + L".png",
                           RenderIconPng(factory.Get(), wic.Get(), size));
        }
        if (argc > 2) {
            WriteFileBytes(argv[2], RenderStripPng(factory.Get(), wic.Get()));
        }
    }
    CoUninitialize();
    return 0;
}
