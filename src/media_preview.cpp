#include "media_preview.hpp"
#include "pdf_preview.hpp"
#include <QBuffer>
#include <QColorSpace>
#include <QImageReader>
#include <QImageWriter>
#include <cstring>

namespace files {
namespace {
namespace pr = plugin_runtime;
constexpr qint64 maxSourcePixels = 16 * 1024 * 1024;

[[noreturn]] void error(pr::ErrorCode code, const char* message)
{
    throw pr::makeError(code, message);
}

void checkpoint(const Cancelled& cancelled)
{
    if (cancelled()) error(pr::ErrorCode::OperationCancelled, "File preview cancelled");
}

QByteArray imageFormat(const QByteArray& source)
{
    if (source.startsWith("\x89PNG\r\n\x1a\n")) return "png";
    if (source.startsWith("\xff\xd8\xff")) return "jpeg";
    if (source.startsWith("BM")) return "bmp";
    if (source.startsWith("GIF87a") || source.startsWith("GIF89a")) return "gif";
    if (source.startsWith("RIFF") && source.mid(8, 4) == "WEBP") return "webp";
    error(pr::ErrorCode::InvalidArgument, "This file type has no local image preview");
}

bool bounded(const QSize& size, qint64 pixels)
{
    return size.width() > 0 && size.height() > 0 && qint64(size.width()) * size.height() <= pixels;
}

QByteArray renderImage(const QByteArray& source, const QByteArray& format, const Cancelled& cancelled)
{
    QBuffer input;
    input.setData(source);
    if (!input.open(QIODevice::ReadOnly)) error(pr::ErrorCode::ConfigIo, "Cannot open image preview buffer");

    QImageReader reader(&input, format);
    reader.setAutoDetectImageFormat(false);
    reader.setAutoTransform(true);
    if (!reader.canRead()) error(pr::ErrorCode::InvalidArgument, "The local image decoder could not open this file");
    if (!bounded(reader.size(), maxSourcePixels))
        error(pr::ErrorCode::InvalidArgument, "Image dimensions exceed the local preview limit");
    checkpoint(cancelled);
    auto image = reader.read();
    if (!bounded(image.size(), maxSourcePixels))
        error(pr::ErrorCode::InvalidArgument, "Image preview could not be decoded");
    const auto limit = maxWorkspaceMediaDimension;
    if (image.width() > limit || image.height() > limit)
        image = image.scaled(limit, limit, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (image.colorSpace().isValid()) image.convertToColorSpace(QColorSpace::SRgb);
    image = image.convertToFormat(QImage::Format_RGBA8888);

    QImage pixels(image.size(), QImage::Format_RGBA8888);
    if (pixels.isNull()) error(pr::ErrorCode::ConfigIo, "Cannot allocate preview pixels");
    for (int row = 0; row < image.height(); ++row) {
        checkpoint(cancelled);
        std::memcpy(pixels.scanLine(row), image.constScanLine(row), size_t(image.width()) * 4);
    }
    QByteArray png;
    QBuffer output(&png);
    if (!output.open(QIODevice::WriteOnly) || !QImageWriter(&output, "png").write(pixels) ||
        png.isEmpty() || png.size() > maxWorkspaceMediaPngBytes)
        error(pr::ErrorCode::ConfigIo, "Cannot encode image preview within its size limit");
    checkpoint(cancelled);
    return png;
}
}

WorkspaceMediaPreview renderMedia(const QByteArray& source, int page, const Cancelled& cancelled)
{
    checkpoint(cancelled);
    if (source.startsWith("%PDF-")) {
        auto raster = renderPdf(source, page, cancelled);
        return {std::move(raster.png), {}, QStringLiteral("application/pdf"), page, raster.pageCount};
    }
    if (page != 0) error(pr::ErrorCode::InvalidArgument, "An image preview only has one page");
    const auto format = imageFormat(source);
    return {renderImage(source, format, cancelled), {}, QStringLiteral("image/") + QString::fromLatin1(format), 0, 1};
}
}
