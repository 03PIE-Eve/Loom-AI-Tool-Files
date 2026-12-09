#pragma once

#include <loom_ai/workspace_query.hpp>
#include <cstddef>
#include <memory>
#include <optional>

namespace files::query_matching {

enum class PathDecision { None, Include, Exclude };

struct ByteMatch {
    std::size_t start, end;
};

// Inputs are UTF-8. Paths are relative to the selected scope, with '/' between
// components. File access and selection stay in the caller's native traversal.
class Matcher {
public:
    explicit Matcher(const loom_ai::ports::WorkspaceQuerySpec& query);
    PathDecision path(const QByteArray& relativeUtf8, bool directory) const;
    std::optional<ByteMatch> firstMatch(const QByteArray& lineUtf8) const;

private:
    std::unique_ptr<void, void (*)(void*)> handle_;
};

class IgnoreRules {
public:
    IgnoreRules(const QByteArray& directoryUtf8, const QByteArray& rulesUtf8);
    PathDecision path(const QByteArray& relativeUtf8, bool directory) const;
    bool hasInvalidRules() const;

private:
    std::unique_ptr<void, void (*)(void*)> handle_;
};

} // namespace files::query_matching
