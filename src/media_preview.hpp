#pragma once

#include "files.hpp"

namespace files {
WorkspaceMediaPreview renderMedia(const QByteArray& source, int page, const Cancelled& cancelled);
}
