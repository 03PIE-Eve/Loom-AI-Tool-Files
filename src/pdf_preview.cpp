#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Data.Pdf.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.h>
#include "pdf_preview.hpp"
#include <loom_ai/workspace_media.hpp>
#include <QtEndian>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace files {
namespace {
namespace pr = plugin_runtime;
namespace pdf = winrt::Windows::Data::Pdf;
namespace streams = winrt::Windows::Storage::Streams;
using pr::ErrorCode;
constexpr int maxDocumentBytes = 16 * 1024 * 1024;
constexpr unsigned maxPages = 1000;

[[noreturn]] void fail(ErrorCode code, const char* message) { throw pr::makeError(code, message); }
void checkpoint(const Cancelled& cancelled)
{
    if (cancelled()) fail(ErrorCode::OperationCancelled, "PDF preview cancelled");
}
struct Apartment {
    Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~Apartment() { winrt::uninit_apartment(); }
    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;
};

template<class Async> auto settle(const Async& operation, const Cancelled& cancelled)
{
    using Status = winrt::Windows::Foundation::AsyncStatus;
    bool stopping = false;
    while (operation.Status() == Status::Started) {
        if (!stopping && cancelled()) {
            stopping = true;
            // Completion may win this race. Keep holding the operation and its
            // streams until the terminal state in either case.
            try { operation.Cancel(); } catch (const winrt::hresult_error&) {}
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    if (stopping || operation.Status() == Status::Canceled) fail(ErrorCode::OperationCancelled, "PDF preview cancelled");
    checkpoint(cancelled);
    return operation.GetResults();
}

PdfRaster render(const QByteArray& source, int index, const Cancelled& cancelled)
{
    Apartment apartment;
    streams::InMemoryRandomAccessStream input;
    {
        streams::DataWriter writer(input);
        const auto* begin = reinterpret_cast<const uint8_t*>(source.constData());
        writer.WriteBytes({begin, begin + source.size()});
        if (settle(writer.StoreAsync(), cancelled) != static_cast<unsigned>(source.size()))
            fail(ErrorCode::ConfigIo, "Failed to stage PDF bytes");
        writer.DetachStream();
    }
    input.Seek(0);
    auto document = settle(pdf::PdfDocument::LoadFromStreamAsync(input), cancelled);
    if (document.IsPasswordProtected()) fail(ErrorCode::InvalidArgument, "Protected PDFs cannot be previewed");
    const auto count = document.PageCount();
    if (count > maxPages) fail(ErrorCode::StepLimitExceeded, "PDF exceeds the preview page limit");
    if (static_cast<unsigned>(index) >= count) fail(ErrorCode::InvalidArgument, "PDF page does not exist");
    auto page = document.GetPage(static_cast<unsigned>(index));
    const auto size = page.Size();
    if (!std::isfinite(size.Width) || !std::isfinite(size.Height) || size.Width <= 0 || size.Height <= 0)
        fail(ErrorCode::InvalidArgument, "Invalid PDF page dimensions");
    const double scale = std::min(1.5, maxWorkspaceMediaDimension / static_cast<double>(std::max(size.Width, size.Height)));
    auto pixels = [scale](double dimension) { return static_cast<unsigned>(std::max(1L, std::lround(dimension * scale))); };
    const auto width = pixels(size.Width), height = pixels(size.Height);
    pdf::PdfPageRenderOptions options;
    options.DestinationWidth(width);
    options.DestinationHeight(height);
    options.BackgroundColor({255, 255, 255, 255});
    options.IsIgnoringHighContrast(true);
    options.BitmapEncoderId(winrt::Windows::Graphics::Imaging::BitmapEncoder::PngEncoderId());
    streams::InMemoryRandomAccessStream raster;
    checkpoint(cancelled);
    settle(page.RenderToStreamAsync(raster, options), cancelled);
    const auto length = raster.Size();
    if (length > maxWorkspaceMediaPngBytes) fail(ErrorCode::StepLimitExceeded, "Rendered PDF page exceeds the PNG byte limit");
    if (length < 24) fail(ErrorCode::ConfigIo, "PDF renderer returned an incomplete PNG");
    streams::DataReader reader(raster.GetInputStreamAt(0));
    const auto available = settle(reader.LoadAsync(static_cast<unsigned>(length)), cancelled);
    if (available != length) fail(ErrorCode::ConfigIo, "PDF renderer returned a short PNG");
    QByteArray png(static_cast<int>(length), Qt::Uninitialized);
    auto* begin = reinterpret_cast<uint8_t*>(png.data());
    reader.ReadBytes({begin, begin + png.size()});
    const auto pngWidth = qFromBigEndian<quint32>(begin + 16), pngHeight = qFromBigEndian<quint32>(begin + 20);
    if (!png.startsWith("\x89PNG\r\n\x1a\n") || png.mid(12, 4) != "IHDR" ||
        !pngWidth || !pngHeight || pngWidth > maxWorkspaceMediaDimension || pngHeight > maxWorkspaceMediaDimension)
        fail(ErrorCode::ConfigIo, "PDF renderer returned unexpected PNG dimensions");
    checkpoint(cancelled);
    return {std::move(png), static_cast<int>(count)};
}
}
PdfRaster renderPdf(const QByteArray& source, int page, const Cancelled& cancelled)
{
    checkpoint(cancelled);
    if (page < 0 || source.isEmpty()) fail(ErrorCode::InvalidArgument, "Invalid PDF preview request");
    if (source.size() > maxDocumentBytes) fail(ErrorCode::StepLimitExceeded, "PDF exceeds the preview byte limit");
    try { return render(source, page, cancelled); }
    catch (const winrt::hresult_error& error) {
        checkpoint(cancelled);
        if (error.code() == RPC_E_CHANGED_MODE) fail(ErrorCode::WrongThread, "PDF preview requires an MTA worker");
        if (error.code() == REGDB_E_CLASSNOTREG || error.code() == E_NOINTERFACE)
            fail(ErrorCode::DependencyMissing, "Windows PDF rendering is unavailable");
        if (error.code() == E_OUTOFMEMORY) fail(ErrorCode::ConfigIo, "Windows could not allocate PDF preview memory");
        if (error.code() == HRESULT_FROM_WIN32(ERROR_WRONG_PASSWORD))
            fail(ErrorCode::InvalidArgument, "Protected PDFs cannot be previewed");
        fail(ErrorCode::InvalidArgument, "Windows could not preview the PDF");
    }
}
}
