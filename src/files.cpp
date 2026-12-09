#include "files.hpp"
#include "media_preview.hpp"
#include "query_matcher.hpp"
#include <QCryptographicHash>
#include <QTextCodec>
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>

namespace files {
namespace {
namespace pr = plugin_runtime;
using pr::ErrorCode;
constexpr int textLimit = 4 * 1024 * 1024;
constexpr int entryLimit = 512;
constexpr int searchEntryLimit = 5000;
constexpr qint64 searchByteLimit = 32 * 1024 * 1024;
constexpr int searchDepthLimit = 32;
constexpr int searchMatchLimit = 100;
constexpr int ignoreFileLimit = 64 * 1024;
constexpr int ignoreBudget = 1024 * 1024;
constexpr int reviewEntryLimit = 512;
constexpr qint64 reviewByteLimit = 8 * 1024 * 1024;
constexpr qint64 reviewFileLimit = 256 * 1024;
constexpr qint64 mediaFileLimit = 16 * 1024 * 1024;

[[noreturn]] void fail(ErrorCode code, const char* reason) { throw pr::makeError(code, reason); }
void checkpoint(const Cancelled& cancelled)
{
    if (cancelled()) fail(ErrorCode::OperationCancelled, "Workspace file request cancelled");
}

bool safeName(const QString& name)
{
    if (name.isEmpty() || name.size() > 255 || name.endsWith('.') || name.endsWith(' ')) return false;
    static const QString banned = QStringLiteral("<>:\"/\\|?*");
    for (const auto ch : name)
        if (ch.unicode() < 32 || banned.contains(ch)) return false;
    const auto device = name.section('.', 0, 0).trimmed().toUpper();
    if (device == "CON" || device == "PRN" || device == "AUX" || device == "NUL" ||
        device == "CONIN$" || device == "CONOUT$" || device == "CLOCK$") return false;
    if (device.size() == 4 && (device.startsWith("COM") || device.startsWith("LPT")) &&
        QStringLiteral("0123456789¹²³").contains(device.back())) return false;
    return true;
}

struct Absolute {
    QString anchor, display;
    QStringList directories;
};

Absolute absolutePath(QString path)
{
    path.replace('\\', '/');
    Absolute out;
    if (path.size() >= 3 && path[1] == ':' && path[2] == '/' &&
        ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z'))) {
        out.display = path.left(3).toUpper();
        out.anchor = QStringLiteral("\\\\?\\") + out.display.left(2) + '\\';
        path.remove(0, 3);
    } else if (path.startsWith("//")) {
        auto parts = path.mid(2).split('/');
        if (parts.size() < 2 || !safeName(parts[0]) || !safeName(parts[1]) ||
            parts[1].compare("pipe", Qt::CaseInsensitive) == 0 ||
            parts[1].compare("mailslot", Qt::CaseInsensitive) == 0)
            fail(ErrorCode::InvalidArgument, "Invalid workspace UNC share");
        const auto server = parts.takeFirst();
        const auto share = parts.takeFirst();
        out.display = "//" + server + '/' + share;
        out.anchor = QStringLiteral("\\\\?\\UNC\\") + server + '\\' + share;
        path = parts.join('/');
    } else {
        fail(ErrorCode::InvalidArgument, "Select an absolute drive or UNC folder");
    }
    if (path.endsWith('/')) path.chop(1);
    if (!path.isEmpty()) out.directories = path.split('/');
    for (const auto& name : out.directories) {
        if (!safeName(name)) fail(ErrorCode::InvalidArgument, "Invalid workspace path component");
        if (!out.display.endsWith('/')) out.display += '/';
        out.display += name;
    }
    return out;
}

QStringList relativePath(const QString& path, bool directory)
{
    if (path.isEmpty() && directory) return {};
    const auto parts = path.split('/');
    for (const auto& name : parts)
        if (!safeName(name)) fail(ErrorCode::InvalidArgument, "Invalid workspace relative path");
    return parts;
}

class Handle {
public:
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle(const Handle&) = delete;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    HANDLE value;
};

void verifyType(HANDLE file, bool directory)
{
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    FILE_STANDARD_INFO standard{};
    if (GetFileType(file) != FILE_TYPE_DISK ||
        !GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
        !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)))
        fail(ErrorCode::ConfigIo, "Cannot verify workspace entry");
    if ((attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) ||
        (standard.Directory != 0) != directory || standard.DeletePending || (!directory && standard.NumberOfLinks != 1))
        fail(ErrorCode::InvalidArgument, "Workspace entry must be an ordinary directory or single-link file");
}

QString physicalPath(HANDLE file)
{
    const auto length = GetFinalPathNameByHandleW(file, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!length || length > 32768) fail(ErrorCode::ConfigIo, "Cannot resolve workspace physical path");
    std::wstring name(length, L'\0');
    const auto count = GetFinalPathNameByHandleW(file, name.data(), length, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!count || count >= length) fail(ErrorCode::ConfigIo, "Cannot verify workspace physical path");
    return QString::fromWCharArray(name.data(), int(count));
}

QString identityOf(HANDLE file)
{
    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id)) ||
        std::all_of(std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier), [](BYTE b) { return b == 0; }))
        fail(ErrorCode::ConfigIo, "Workspace root has no stable file identity");
    return QString::number(id.VolumeSerialNumber, 16) + ':' +
           QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(id.FileId.Identifier), 16).toHex());
}

DWORD accessFor(bool directory, bool listDirectory)
{
    return FILE_READ_ATTRIBUTES | SYNCHRONIZE |
           (directory ? (FILE_TRAVERSE | (listDirectory ? FILE_LIST_DIRECTORY : 0)) : FILE_READ_DATA);
}

struct Chain {
    enum class Access { Content, Optional, Metadata };
    std::vector<Handle> handles;
    QString physical;

    HANDLE last() const { return handles.back().value; }
    void leave(QString parent)
    {
        handles.pop_back();
        physical = std::move(parent);
    }
    template<class F> bool within(const QString& name, bool directory, F visit, Access access = Access::Content)
    {
        auto parent = physical;
        if (!child(name, directory, directory, access)) return false;
        struct Restore {
            Chain& chain;
            QString parent;
            ~Restore() { chain.leave(std::move(parent)); }
        } restore{*this, std::move(parent)};
        visit();
        return true;
    }
    bool child(const QString& name, bool directory, bool listDirectory, Access access = Access::Content)
    {
        UNICODE_STRING component{};
        component.Buffer = const_cast<PWSTR>(reinterpret_cast<const WCHAR*>(name.utf16()));
        component.Length = component.MaximumLength = static_cast<USHORT>(name.size() * sizeof(WCHAR));
        OBJECT_ATTRIBUTES attributes{};
        InitializeObjectAttributes(&attributes, &component, OBJ_CASE_INSENSITIVE, last(), nullptr);
        IO_STATUS_BLOCK io{};
        HANDLE raw = INVALID_HANDLE_VALUE;
        const auto rights = access == Access::Metadata ? FILE_READ_ATTRIBUTES | SYNCHRONIZE : accessFor(directory, listDirectory);
        const auto status = NtOpenFile(&raw, rights, &attributes, &io,
            directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ,
            FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT | (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE));
        if (!NT_SUCCESS(status)) {
            if (access == Access::Optional) {
                switch (static_cast<ULONG>(status)) {
                case 0xC000000F: // STATUS_NO_SUCH_FILE
                case 0xC0000034: // STATUS_OBJECT_NAME_NOT_FOUND
                case 0xC000003A: // STATUS_OBJECT_PATH_NOT_FOUND
                case 0xC00000BA: // STATUS_FILE_IS_A_DIRECTORY
                case 0xC0000103: // STATUS_NOT_A_DIRECTORY
                    return false;
                }
            }
            fail(ErrorCode::ConfigIo, "Cannot open workspace entry");
        }
        Handle file(raw);
        verifyType(raw, directory);
        const auto location = physicalPath(raw);
        const auto prefix = physical.endsWith('\\') ? physical : physical + '\\';
        if (!location.startsWith(prefix, Qt::CaseSensitive) || location.size() == prefix.size() ||
            location.indexOf('\\', prefix.size()) != -1)
            fail(ErrorCode::ConfigConflict, "Workspace entry resolved outside its parent");
        handles.push_back(std::move(file));
        physical = location;
        return true;
    }
};

Chain openRoot(const Absolute& path, bool listRoot, const Cancelled& cancelled)
{
    checkpoint(cancelled);
    const auto handle = CreateFileW(reinterpret_cast<const WCHAR*>(path.anchor.utf16()),
        accessFor(true, listRoot && path.directories.isEmpty()), FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) fail(ErrorCode::ConfigIo, "Cannot open workspace drive or share");
    Handle anchor(handle);
    Chain chain;
    chain.handles.push_back(std::move(anchor));
    verifyType(handle, true);
    chain.physical = physicalPath(handle);
    for (int i = 0; i < path.directories.size(); ++i) {
        checkpoint(cancelled);
        chain.child(path.directories[i], true, listRoot && i + 1 == path.directories.size());
    }
    return chain;
}

Chain selected(const WorkspaceRoot& root, const QString& path, bool directory, const Cancelled& cancelled)
{
    checkpoint(cancelled);
    const auto parts = relativePath(path, directory);
    auto chain = openRoot(absolutePath(root.path), directory && parts.isEmpty(), cancelled);
    if (identityOf(chain.last()) != root.identity)
        fail(ErrorCode::ConfigConflict, "Workspace root was replaced");
    for (int i = 0; i < parts.size(); ++i) {
        checkpoint(cancelled);
        const bool last = i + 1 == parts.size();
        chain.child(parts[i], !last || directory, last && directory);
    }
    return chain;
}

template<class F> void entries(HANDLE directory, const Cancelled& cancelled, F visit)
{
    struct alignas(FILE_ID_BOTH_DIR_INFO) DirectoryBuffer { std::array<BYTE, 64 * 1024> bytes; };
    auto storage = std::make_unique<DirectoryBuffer>();
    auto& buffer = storage->bytes;
    auto operation = FileIdBothDirectoryRestartInfo;
    for (;;) {
        checkpoint(cancelled);
        if (!GetFileInformationByHandleEx(directory, operation, buffer.data(), DWORD(buffer.size()))) {
            if (GetLastError() == ERROR_NO_MORE_FILES) break;
            fail(ErrorCode::ConfigIo, "Cannot enumerate workspace folder");
        }
        operation = FileIdBothDirectoryInfo;
        constexpr auto header = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
        std::size_t offset = 0;
        for (;;) {
            checkpoint(cancelled);
            const auto remaining = buffer.size() - offset;
            if (remaining < header) fail(ErrorCode::ConfigIo, "Invalid directory entry");
            const auto& entry = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer.data() + offset);
            const auto size = entry.NextEntryOffset ? entry.NextEntryOffset : remaining;
            if (size < header || size > remaining || entry.FileNameLength > size - header ||
                entry.FileNameLength % sizeof(WCHAR) != 0 || (entry.NextEntryOffset % alignof(FILE_ID_BOTH_DIR_INFO)) != 0)
                fail(ErrorCode::ConfigIo, "Invalid directory entry");
            const auto name = QString::fromWCharArray(entry.FileName, int(entry.FileNameLength / sizeof(WCHAR)));
            const bool available = safeName(name) && !(entry.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE));
            if (!visit(name, bool(entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY), available, entry.FileAttributes)) return;
            if (!entry.NextEntryOffset) break;
            offset += entry.NextEntryOffset;
        }
    }
}

struct FileBytes {
    QByteArray bytes, sha;
};

std::optional<FileBytes> readBytes(HANDLE file, const QByteArray& expected, const Cancelled& cancelled,
                                   qint64& budget, qint64 maxFile)
{
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size)) fail(ErrorCode::ConfigIo, "Cannot determine workspace file size");
    if (size.QuadPart < 0 || size.QuadPart > maxFile) fail(ErrorCode::InvalidArgument, "File exceeds the preview size limit");
    if (size.QuadPart > budget) return {};
    budget -= size.QuadPart;
    QByteArray bytes(int(size.QuadPart), Qt::Uninitialized);
    for (int offset = 0; offset < bytes.size();) {
        checkpoint(cancelled);
        DWORD count = 0;
        const auto chunk = DWORD(std::min(64 * 1024, bytes.size() - offset));
        if (!ReadFile(file, bytes.data() + offset, chunk, &count, nullptr) || !count)
            fail(ErrorCode::ConfigIo, "Cannot read workspace file");
        offset += int(count);
    }
    checkpoint(cancelled);
    auto sha = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    if (!expected.isEmpty() && expected != sha) fail(ErrorCode::ConfigConflict, "Workspace file content changed");
    return FileBytes{std::move(bytes), std::move(sha)};
}

struct DecodedText {
    QByteArray bytes, sha;
    QString text;
};

std::optional<DecodedText> readHandle(HANDLE file, const QByteArray& expected, const Cancelled& cancelled,
                                      qint64& budget, qint64 maxFile = textLimit)
{
    auto source = readBytes(file, expected, cancelled, budget, maxFile);
    if (!source) return {};
    QTextCodec::ConverterState state;
    auto text = QTextCodec::codecForName("UTF-8")->toUnicode(source->bytes.constData(), source->bytes.size(), &state);
    if (state.invalidChars || state.remainingChars || text.contains(QChar::Null))
        fail(ErrorCode::InvalidArgument, "Workspace file is not UTF-8 text");
    checkpoint(cancelled);
    return DecodedText{std::move(source->bytes), std::move(source->sha), std::move(text)};
}

using query_matching::IgnoreRules;
using query_matching::Matcher;
using query_matching::PathDecision;

bool vcsMetadata(const QString& name)
{
    static const QStringList names{".git", ".svn", ".hg", ".bzr", ".jj", ".sl"};
    return names.contains(name, Qt::CaseInsensitive);
}

QString joinRelative(const QString& prefix, const QString& name)
{
    return prefix.isEmpty() ? name : prefix + '/' + name;
}

struct IgnoreLayer {
    const IgnoreLayer* parent = nullptr;
    // Highest-priority rule types come first. The last two originate in Git.
    std::array<std::optional<IgnoreRules>, 4> rules;
    bool gitRoot = false;

    bool insideGit() const { return gitRoot || (parent && parent->insideGit()); }

    PathDecision path(const QByteArray& relative, bool directory) const
    {
        for (std::size_t index = 0; index < rules.size(); ++index) {
            for (auto* layer = this; layer; layer = layer->parent) {
                if (const auto& rule = layer->rules[index]) {
                    const auto decision = rule->path(relative, directory);
                    if (decision != PathDecision::None) return decision;
                }
                if (index >= 2 && layer->gitRoot) break;
            }
        }
        return PathDecision::None;
    }
};

QString excerpt(QStringView line, qsizetype start)
{
    auto left = std::max<qsizetype>(0, start - 60);
    auto right = std::min(left + 240, line.size());
    if (left > 0 && line.at(left).isLowSurrogate()) ++left;
    if (right < line.size() && line.at(right).isLowSurrogate()) --right;
    return line.mid(left, right - left).toString();
}

std::pair<int, int> utf16Range(const QByteArray& line, query_matching::ByteMatch match)
{
    if (match.start > match.end || match.end > static_cast<std::size_t>(line.size()))
        fail(ErrorCode::AbiProtocol, "Workspace regex returned an invalid byte range");
    // A byte-mode expression may match part of a UTF-8 scalar. Highlight the
    // containing scalar in the UTF-16 preview, or anchor a zero-width match at its start.
    int start = int(match.start), end = int(match.end);
    const auto continuation = [&](int at) { return at < line.size() && (static_cast<unsigned char>(line.at(at)) & 0xC0) == 0x80; };
    while (start > 0 && continuation(start)) --start;
    if (match.start == match.end) end = start;
    else while (continuation(end)) ++end;
    auto* utf8 = QTextCodec::codecForName("UTF-8");
    QTextCodec::ConverterState fromStart(QTextCodec::IgnoreHeader), fromMatch(QTextCodec::IgnoreHeader);
    return {utf8->toUnicode(line.constData(), start, &fromStart).size(),
            utf8->toUnicode(line.constData() + start, end - start, &fromMatch).size()};
}

bool modifiedFirst(const WorkspacePathMatch& a, const WorkspacePathMatch& b)
{
    return a.modifiedUtcMilliseconds == b.modifiedUtcMilliseconds ? a.relativeFile < b.relativeFile :
        a.modifiedUtcMilliseconds < b.modifiedUtcMilliseconds;
}

struct Search {
    Search(const QString& query, const Cancelled& cancelled) : query(query), cancelled(cancelled) {}
    Search(const WorkspaceQuerySpec& spec, const Cancelled& cancelled)
        : query(spec.pattern), cancelled(cancelled), pattern(spec), kind(spec.kind) {}

    QString query;
    const Cancelled& cancelled;
    WorkspaceMatches output;
    WorkspaceQueryResult advanced;
    std::optional<Matcher> pattern;
    WorkspaceQueryKind kind = WorkspaceQueryKind::Glob;
    int remainingEntries = searchEntryLimit;
    qint64 remainingBytes = searchByteLimit;
    qint64 remainingRules = ignoreBudget;
    bool limitReached = false;

    bool regex() const { return pattern && kind == WorkspaceQueryKind::Regex; }
    bool glob() const { return pattern && kind == WorkspaceQueryKind::Glob; }

    void truncated()
    {
        if (pattern) advanced.truncated = true;
        else output.truncated = true;
    }

    void stopAtLimit()
    {
        limitReached = true;
        truncated();
    }

    void pathHit(HANDLE file, const QString& path)
    {
        FILE_BASIC_INFO info{};
        if (!GetFileInformationByHandleEx(file, FileBasicInfo, &info, sizeof(info)) || info.LastWriteTime.QuadPart < 0)
            fail(ErrorCode::ConfigIo, "Cannot determine workspace file modification time");
        constexpr qint64 unixEpochInMilliseconds = 11644473600000LL;
        WorkspacePathMatch hit{path, info.LastWriteTime.QuadPart / 10000 - unixEpochInMilliseconds};
        if (advanced.paths.size() < maxWorkspaceQueryMatches) {
            advanced.paths.append(std::move(hit));
        } else {
            truncated();
            auto last = std::max_element(advanced.paths.begin(), advanced.paths.end(), modifiedFirst);
            if (modifiedFirst(hit, *last)) *last = std::move(hit);
        }
    }

    std::optional<IgnoreRules> ignoreFile(Chain& chain, const QString& name, const QByteArray& directory)
    {
        std::optional<IgnoreRules> out;
        try {
            chain.within(name, false, [&] {
                const auto source = readHandle(chain.last(), {}, cancelled, remainingRules, ignoreFileLimit);
                if (!source) { truncated(); return; }
                out.emplace(directory, source->text.toUtf8());
                if (out->hasInvalidRules()) truncated();
            }, Chain::Access::Optional);
        } catch (const pr::ErrorInfo& error) {
            if (error.code == ErrorCode::OperationCancelled) throw;
            truncated();
        }
        return out;
    }

    IgnoreLayer ignoreLayer(Chain& chain, const QString& relative, const IgnoreLayer* parent)
    {
        IgnoreLayer layer;
        layer.parent = parent;
        const auto directory = relative.toUtf8();
        try {
            layer.gitRoot = chain.within(".git", true, [&] {
                layer.gitRoot = true;
                chain.within("info", true, [&] {
                    layer.rules[3] = ignoreFile(chain, "exclude", directory);
                }, Chain::Access::Optional);
            }, Chain::Access::Optional);
            if (!layer.gitRoot) layer.gitRoot = chain.within(".git", false, [] {}, Chain::Access::Optional);
        } catch (const pr::ErrorInfo& error) {
            if (error.code == ErrorCode::OperationCancelled) throw;
            truncated();
        }
        checkpoint(cancelled);
        layer.rules[0] = ignoreFile(chain, ".rgignore", directory);
        layer.rules[1] = ignoreFile(chain, ".ignore", directory);
        if (layer.insideGit()) layer.rules[2] = ignoreFile(chain, ".gitignore", directory);
        return layer;
    }

    bool accepts(const QString& name, const QString& path, bool directory, DWORD attributes, const IgnoreLayer& rules) const
    {
        if (!pattern) return true;
        if (glob() && vcsMetadata(name)) return false;
        const auto relative = path.toUtf8();
        const auto overrideDecision = pattern->path(relative, directory);
        if (overrideDecision != PathDecision::None) return overrideDecision == PathDecision::Include;
        if (glob()) return directory || query.startsWith('!');
        const auto decision = rules.path(relative, directory);
        if (decision != PathDecision::None) return decision == PathDecision::Include;
        return !name.startsWith('.') && !(attributes & FILE_ATTRIBUTE_HIDDEN);
    }

    void matchFile(Chain& chain, const QString& path)
    {
        const auto file = readHandle(chain.last(), {}, cancelled, remainingBytes);
        if (!file) { stopAtLimit(); return; }
        const QStringView text(file->text);
        int start = 0;
        for (qint64 line = 1; start < text.size(); ++line) {
            checkpoint(cancelled);
            const auto newline = text.indexOf(QChar('\n'), start);
            const auto end = newline < 0 ? text.size() : newline;
            auto current = text.mid(start, end - start);
            if (current.endsWith(QChar('\r'))) current.chop(1);
            if (regex()) {
                const auto encoded = current.toString().toUtf8();
                if (const auto match = pattern->firstMatch(encoded)) {
                    if (advanced.matches.size() == maxWorkspaceQueryMatches) { stopAtLimit(); return; }
                    const auto range = utf16Range(encoded, *match);
                    advanced.matches.append({{path, line, excerpt(current, range.first), file->sha}, range.first, range.second});
                }
            } else {
                const auto at = current.indexOf(query, 0, Qt::CaseInsensitive);
                if (at >= 0) {
                    if (output.matches.size() == searchMatchLimit) { stopAtLimit(); return; }
                    output.matches.append({path, line, excerpt(current, at), file->sha});
                }
            }
            start = int(end + 1);
        }
    }

    void visit(Chain& chain, const QString& prefix, const QString& relative, int depth, const IgnoreLayer* parent = nullptr)
    {
        const auto rules = regex() ? ignoreLayer(chain, relative, parent) : IgnoreLayer{};
        entries(chain.last(), cancelled, [&](const QString& name, bool directory, bool available, DWORD attributes) {
            if (!remainingEntries) { stopAtLimit(); return false; }
            --remainingEntries;
            if (!available) return true;
            const auto path = joinRelative(relative, name);
            if (!accepts(name, path, directory, attributes, rules)) return true;
            if (directory && depth == searchDepthLimit) { truncated(); return true; }
            try {
                chain.within(name, directory, [&] {
                    if (directory) visit(chain, prefix, path, depth + 1, &rules);
                    else if (glob()) pathHit(chain.last(), joinRelative(prefix, path));
                    else matchFile(chain, joinRelative(prefix, path));
                }, !directory && glob() ? Chain::Access::Metadata : Chain::Access::Content);
            } catch (const pr::ErrorInfo& error) {
                if (error.code == ErrorCode::OperationCancelled) throw;
                if (directory) truncated();
                else if (pattern) ++advanced.skippedFiles;
                else ++output.skippedFiles;
            }
            return !limitReached;
        });
    }
};

struct Capture {
    const Cancelled& cancelled;
    WorkspaceReviewSnapshot snapshot;
    int remainingEntries = searchEntryLimit;
    qint64 remainingBytes = reviewByteLimit;

    void visit(Chain& chain, const QString& relative, int depth)
    {
        entries(chain.last(), cancelled, [&](const QString& name, bool directory, bool available, DWORD) {
            if (!remainingEntries) { snapshot.incomplete = true; return false; }
            --remainingEntries;
            if (!safeName(name) || name.compare(QStringLiteral(".git"), Qt::CaseInsensitive) == 0) return true;
            const auto path = relative.isEmpty() ? name : relative + '/' + name;
            if (directory && depth == searchDepthLimit) { snapshot.incomplete = true; return true; }
            if (!directory && snapshot.files.size() == reviewEntryLimit) { snapshot.incomplete = true; return false; }
            if (!available) {
                if (directory) snapshot.incomplete = true;
                else snapshot.files.append({path, {}, {}});
                return true;
            }
            try {
                chain.within(name, directory, [&] {
                    if (directory) {
                        visit(chain, path, depth + 1);
                    } else {
                        auto file = readHandle(chain.last(), {}, cancelled, remainingBytes, reviewFileLimit);
                        if (file) snapshot.files.append({path, std::move(file->bytes), std::move(file->sha)});
                        else snapshot.files.append({path, {}, {}});
                    }
                });
            } catch (const pr::ErrorInfo& error) {
                if (error.code == ErrorCode::OperationCancelled) throw;
                if (directory) snapshot.incomplete = true;
                else snapshot.files.append({path, {}, {}});
            }
            return true;
        });
    }
};
}

WorkspaceRoot identify(const QString& path, const Cancelled& cancelled)
{
    const auto absolute = absolutePath(path);
    const auto chain = openRoot(absolute, false, cancelled);
    return {absolute.display, identityOf(chain.last())};
}

WorkspaceListing list(const WorkspaceRoot& root, const QString& relative, const Cancelled& cancelled)
{
    const auto chain = selected(root, relative, true, cancelled);
    WorkspaceListing output;
    entries(chain.last(), cancelled, [&](const QString& name, bool directory, bool available, DWORD) {
        if (!available) return true;
        if (output.entries.size() == entryLimit) { output.truncated = true; return false; }
        output.entries.append({name, directory});
        return true;
    });
    std::sort(output.entries.begin(), output.entries.end(), [](const WorkspaceEntry& a, const WorkspaceEntry& b) {
        if (a.directory != b.directory) return a.directory;
        return a.name < b.name;
    });
    return output;
}

WorkspaceText read(const WorkspaceRoot& root, const QString& relative, const QByteArray& expected, const Cancelled& cancelled)
{
    const auto chain = selected(root, relative, false, cancelled);
    qint64 budget = textLimit;
    auto result = readHandle(chain.last(), expected, cancelled, budget).value();
    return {std::move(result.bytes), std::move(result.sha)};
}

WorkspaceMatches search(const WorkspaceRoot& root, const QString& relative, const QString& query, const Cancelled& cancelled)
{
    if (query.trimmed().isEmpty() || query.size() > 160 ||
        query.contains('\r') || query.contains('\n') || query.contains(QChar::Null))
        fail(ErrorCode::InvalidArgument, "Enter one text query of up to 160 characters");
    auto chain = selected(root, relative, true, cancelled);
    Search search{query, cancelled};
    search.visit(chain, relative, {}, 0);
    checkpoint(cancelled);
    return std::move(search.output);
}

WorkspaceQueryResult query(const WorkspaceRoot& root, const QString& relative, const WorkspaceQuerySpec& spec, const Cancelled& cancelled)
{
    const auto valid = [](const QString& value) {
        return !value.isEmpty() && value.size() <= maxWorkspaceQueryPattern && !value.contains('\r') &&
            !value.contains('\n') && !value.contains(QChar::Null);
    };
    if ((spec.kind != WorkspaceQueryKind::Glob && spec.kind != WorkspaceQueryKind::Regex) || !valid(spec.pattern) ||
        (spec.kind == WorkspaceQueryKind::Glob && spec.pattern.trimmed().isEmpty()) ||
        (!spec.include.isEmpty() && (spec.kind == WorkspaceQueryKind::Glob || !valid(spec.include) || spec.include.trimmed().isEmpty())))
        fail(ErrorCode::InvalidArgument, "Invalid workspace query or include pattern");
    auto chain = selected(root, relative, true, cancelled);
    Search search(spec, cancelled);
    if (spec.kind == WorkspaceQueryKind::Glob) {
        const auto parts = root.path.split('/') + relativePath(relative, true);
        if (std::any_of(parts.cbegin(), parts.cend(), vcsMetadata)) return {};
    }
    search.visit(chain, relative, {}, 0);
    checkpoint(cancelled);
    if (spec.kind == WorkspaceQueryKind::Glob)
        std::sort(search.advanced.paths.begin(), search.advanced.paths.end(), modifiedFirst);
    return std::move(search.advanced);
}

WorkspaceReviewSnapshot capture(const WorkspaceRoot& root, const QString& relative, const Cancelled& cancelled)
{
    const auto parts = relativePath(relative, true);
    for (const auto& part : parts)
        if (part.compare(QStringLiteral(".git"), Qt::CaseInsensitive) == 0)
            fail(ErrorCode::InvalidArgument, "Version control metadata is outside review scope");
    auto chain = selected(root, relative, true, cancelled);
    Capture review{cancelled, {root, relative, {}, false}};
    review.visit(chain, relative, 0);
    checkpoint(cancelled);
    return std::move(review.snapshot);
}

WorkspaceMediaPreview previewMedia(const WorkspaceRoot& root, const QString& relative, int page,
                                   const QByteArray& expected, const Cancelled& cancelled)
{
    if (page < 0 || (page > 0 && expected.isEmpty()))
        fail(ErrorCode::InvalidArgument, "Select the first page before opening another page");
    const auto source = [&] {
        const auto chain = selected(root, relative, false, cancelled);
        qint64 budget = mediaFileLimit;
        return readBytes(chain.last(), expected, cancelled, budget, mediaFileLimit).value();
    }();
    checkpoint(cancelled);
    auto preview = renderMedia(source.bytes, page, cancelled);
    preview.sha256 = source.sha;
    checkpoint(cancelled);
    return preview;
}
} // namespace files
