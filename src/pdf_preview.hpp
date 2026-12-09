#pragma once
#include "files.hpp"

namespace files {
struct PdfRaster {
    QByteArray png;
    int pageCount = 0;
};
// The Files worker supplies the verified snapshot. Pages are zero-based.
PdfRaster renderPdf(const QByteArray& source, int page, const Cancelled& cancelled);
}
