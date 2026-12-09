#pragma once
#include <loom_ai/workspace_files.hpp>
#include <loom_ai/workspace_search.hpp>
#include <loom_ai/workspace_review.hpp>
#include <loom_ai/workspace_media.hpp>
#include <loom_ai/workspace_query.hpp>
#include <functional>

namespace files {
using Cancelled = std::function<bool()>;
using namespace loom_ai::ports;
WorkspaceRoot identify(const QString& path, const Cancelled& cancelled);
WorkspaceListing list(const WorkspaceRoot& root, const QString& relative, const Cancelled& cancelled);
WorkspaceText read(const WorkspaceRoot& root, const QString& relative, const QByteArray& expected, const Cancelled& cancelled);
WorkspaceMatches search(const WorkspaceRoot& root, const QString& relative, const QString& query,
                        const Cancelled& cancelled);
WorkspaceQueryResult query(const WorkspaceRoot&, const QString& relative, const WorkspaceQuerySpec&, const Cancelled&);
WorkspaceReviewSnapshot capture(const WorkspaceRoot&, const QString& relative, const Cancelled&);
WorkspaceReviewReport compare(const WorkspaceReviewSnapshot& before, const WorkspaceReviewSnapshot& after,
                              const Cancelled&);
WorkspaceMediaPreview previewMedia(const WorkspaceRoot&, const QString& relative, int page,
                                   const QByteArray& expected, const Cancelled&);
}
