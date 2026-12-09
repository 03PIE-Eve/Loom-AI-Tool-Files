#include "query_matcher.hpp"
#include <array>
#include <cstdint>

extern "C" {
void* loom_workspace_matcher_create(std::uint32_t, const char*, std::size_t, const char*, std::size_t, char*, std::size_t);
void* loom_workspace_ignore_create(const char*, std::size_t, const char*, std::size_t, char*, std::size_t);
void loom_workspace_matcher_drop(void*);
void loom_workspace_ignore_drop(void*);
std::uint8_t loom_workspace_ignore_has_invalid_rules(const void*);
int loom_workspace_matcher_path(const void*, const char*, std::size_t, std::uint8_t);
int loom_workspace_ignore_path(const void*, const char*, std::size_t, std::uint8_t);
int loom_workspace_matcher_first(const void*, const char*, std::size_t, std::size_t*, std::size_t*);
}

namespace files::query_matching {
namespace {

using plugin_runtime::ErrorCode;
using loom_ai::ports::WorkspaceQueryKind;

PathDecision decision(int status)
{
    if (status == 0) return PathDecision::None;
    if (status == 1) return PathDecision::Include;
    if (status == 2) return PathDecision::Exclude;
    throw plugin_runtime::makeError(ErrorCode::InvalidArgument, "Invalid workspace query path");
}

} // namespace

Matcher::Matcher(const loom_ai::ports::WorkspaceQuerySpec& query)
    : handle_(nullptr, loom_workspace_matcher_drop)
{
    if (query.kind != WorkspaceQueryKind::Glob && query.kind != WorkspaceQueryKind::Regex)
        throw plugin_runtime::makeError(ErrorCode::InvalidArgument, "Unknown workspace query mode");
    const auto pattern = query.pattern.toUtf8();
    const auto include = query.include.toUtf8();
    std::array<char, 512> error{};
    handle_.reset(loom_workspace_matcher_create(query.kind == WorkspaceQueryKind::Glob ? 0 : 1,
        pattern.constData(), std::size_t(pattern.size()), include.constData(), std::size_t(include.size()), error.data(), error.size()));
    if (!handle_) throw plugin_runtime::makeError(ErrorCode::InvalidArgument, error.data());
}

PathDecision Matcher::path(const QByteArray& relativeUtf8, bool directory) const
{
    return decision(loom_workspace_matcher_path(handle_.get(), relativeUtf8.constData(), std::size_t(relativeUtf8.size()), directory));
}

std::optional<ByteMatch> Matcher::firstMatch(const QByteArray& lineUtf8) const
{
    ByteMatch match{};
    const auto status = loom_workspace_matcher_first(handle_.get(), lineUtf8.constData(), std::size_t(lineUtf8.size()), &match.start, &match.end);
    if (status == 0) return {};
    if (status == 1 && match.start <= match.end && match.end <= std::size_t(lineUtf8.size())) return match;
    throw plugin_runtime::makeError(ErrorCode::InvalidArgument, "Could not match the workspace text line");
}

IgnoreRules::IgnoreRules(const QByteArray& directoryUtf8, const QByteArray& rulesUtf8)
    : handle_(nullptr, loom_workspace_ignore_drop)
{
    std::array<char, 512> error{};
    handle_.reset(loom_workspace_ignore_create(directoryUtf8.constData(), std::size_t(directoryUtf8.size()),
        rulesUtf8.constData(), std::size_t(rulesUtf8.size()), error.data(), error.size()));
    if (!handle_) throw plugin_runtime::makeError(ErrorCode::InvalidArgument, error.data());
}

PathDecision IgnoreRules::path(const QByteArray& relativeUtf8, bool directory) const
{
    return decision(loom_workspace_ignore_path(handle_.get(), relativeUtf8.constData(), std::size_t(relativeUtf8.size()), directory));
}

bool IgnoreRules::hasInvalidRules() const
{
    return loom_workspace_ignore_has_invalid_rules(handle_.get()) != 0;
}

} // namespace files::query_matching
