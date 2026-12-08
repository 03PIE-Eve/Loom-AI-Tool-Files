#include "files.hpp"
#include <QCryptographicHash>
#include <QTextCodec>
#include <algorithm>
#include <array>
#include <cstddef>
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
    std::vector<Handle> handles;
    QString physical;

    HANDLE last() const { return handles.back().value; }
    void child(const QString& name, bool directory, bool listDirectory)
    {
        UNICODE_STRING component{};
        component.Buffer = const_cast<PWSTR>(reinterpret_cast<const WCHAR*>(name.utf16()));
        component.Length = component.MaximumLength = static_cast<USHORT>(name.size() * sizeof(WCHAR));
        OBJECT_ATTRIBUTES attributes{};
        InitializeObjectAttributes(&attributes, &component, OBJ_CASE_INSENSITIVE, last(), nullptr);
        IO_STATUS_BLOCK io{};
        HANDLE raw = INVALID_HANDLE_VALUE;
        const auto status = NtOpenFile(&raw, accessFor(directory, listDirectory), &attributes, &io,
            directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ,
            FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT | (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE));
        if (!NT_SUCCESS(status)) fail(ErrorCode::ConfigIo, "Cannot open workspace entry");
        Handle file(raw);
        verifyType(raw, directory);
        const auto location = physicalPath(raw);
        const auto prefix = physical.endsWith('\\') ? physical : physical + '\\';
        if (!location.startsWith(prefix, Qt::CaseSensitive) || location.size() == prefix.size() ||
            location.indexOf('\\', prefix.size()) != -1)
            fail(ErrorCode::ConfigConflict, "Workspace entry resolved outside its parent");
        handles.push_back(std::move(file));
        physical = location;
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
}

WorkspaceRoot identify(const QString& path, const Cancelled& cancelled)
{
    const auto absolute = absolutePath(path);
    const auto chain = openRoot(absolute, false, cancelled);
    return {absolute.display, identityOf(chain.last())};
}

WorkspaceListing list(const WorkspaceRoot& root, const QString& relative, const Cancelled& cancelled)
{
    auto chain = selected(root, relative, true, cancelled);
    WorkspaceListing output;
    alignas(FILE_ID_BOTH_DIR_INFO) std::array<BYTE, 64 * 1024> buffer;
    auto operation = FileIdBothDirectoryRestartInfo;
    while (!output.truncated) {
        checkpoint(cancelled);
        if (!GetFileInformationByHandleEx(chain.last(), operation, buffer.data(), DWORD(buffer.size()))) {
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
            if (safeName(name) && !(entry.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) {
                if (output.entries.size() == entryLimit) { output.truncated = true; break; }
                output.entries.append({name, bool(entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)});
            }
            if (!entry.NextEntryOffset) break;
            offset += entry.NextEntryOffset;
        }
    }
    std::sort(output.entries.begin(), output.entries.end(), [](const WorkspaceEntry& a, const WorkspaceEntry& b) {
        if (a.directory != b.directory) return a.directory;
        return a.name < b.name;
    });
    return output;
}

WorkspaceText read(const WorkspaceRoot& root, const QString& relative, const QByteArray& expected, const Cancelled& cancelled)
{
    auto chain = selected(root, relative, false, cancelled);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(chain.last(), &size)) fail(ErrorCode::ConfigIo, "Cannot determine workspace file size");
    if (size.QuadPart < 0 || size.QuadPart > textLimit) fail(ErrorCode::InvalidArgument, "Text preview exceeds 4 MiB");
    QByteArray bytes(int(size.QuadPart), Qt::Uninitialized);
    for (int offset = 0; offset < bytes.size();) {
        checkpoint(cancelled);
        DWORD count = 0;
        const auto chunk = DWORD(std::min(64 * 1024, bytes.size() - offset));
        if (!ReadFile(chain.last(), bytes.data() + offset, chunk, &count, nullptr) || !count)
            fail(ErrorCode::ConfigIo, "Cannot read workspace text");
        offset += int(count);
    }
    checkpoint(cancelled);
    const auto sha = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    if (!expected.isEmpty() && expected != sha) fail(ErrorCode::ConfigConflict, "Workspace file content changed");
    QTextCodec::ConverterState state;
    const auto text = QTextCodec::codecForName("UTF-8")->toUnicode(bytes.constData(), bytes.size(), &state);
    if (state.invalidChars || state.remainingChars || text.contains(QChar::Null))
        fail(ErrorCode::InvalidArgument, "Workspace file is not UTF-8 text");
    checkpoint(cancelled);
    return {std::move(bytes), sha};
}
} // namespace files
