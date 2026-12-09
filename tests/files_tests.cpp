#include "files.hpp"
#include <QBuffer>
#include <QColorSpace>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QTemporaryDir>
#include <array>
#include <cstring>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

namespace {
using namespace files;
using plugin_runtime::ErrorCode;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
const Cancelled active = [] { return false; };

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    CHECK(file.write(bytes) == bytes.size());
    CHECK(file.flush());
}

template<typename F> void rejected(F fn, std::optional<ErrorCode> expected = {})
{
    try {
        fn();
    } catch (const plugin_runtime::ErrorInfo& e) {
        if (expected) CHECK(e.code == *expected);
        return;
    }
    throw std::runtime_error("workspace path unexpectedly accepted");
}

bool contains(const WorkspaceListing& listing, const QString& name)
{
    for (const auto& e : listing.entries) if (e.name == name) return true;
    return false;
}

// A local mount-point reparse record works on NTFS without symlink privileges.
void junction(const QString& path, const QString& destination)
{
    CHECK(QDir().mkdir(path));
    const auto native = QDir::toNativeSeparators(destination);
    const auto target = QStringLiteral("\\??\\") + native;
    const WORD subBytes = WORD(target.size() * 2), printBytes = WORD(native.size() * 2);
    struct Header {
        DWORD tag;
        WORD length, reserved, subOffset, subLength, printOffset, printLength;
    } header{IO_REPARSE_TAG_MOUNT_POINT, WORD(8 + subBytes + printBytes + 4), 0, 0, subBytes,
             WORD(subBytes + 2), printBytes};
    static_assert(sizeof(Header) == 16);
    QByteArray buffer(int(header.length) + 8, '\0');
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(header), target.utf16(), subBytes);
    std::memcpy(buffer.data() + sizeof(header) + header.printOffset, native.utf16(), printBytes);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    CHECK(handle != INVALID_HANDLE_VALUE);
    DWORD ignored = 0;
    const auto ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(), DWORD(buffer.size()),
                                    nullptr, 0, &ignored, nullptr);
    CloseHandle(handle);
    CHECK(ok);
}

void test()
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto base = temp.filePath("selected");
    const auto outside = temp.filePath("selected-sibling");
    CHECK(QDir().mkpath(base + "/子目录"));
    CHECK(QDir().mkdir(outside));
    const auto text = QByteArray::fromHex("efbbbf") + QStringLiteral("正文🌳\r\n").toUtf8();
    const auto digest = QCryptographicHash::hash(text, QCryptographicHash::Sha256).toHex();
    write(base + "/子目录/节录.md", text);
    write(outside + "/private.txt", "outside");

    const auto root = identify(base, active);
    CHECK(root.path == base && !root.identity.isEmpty());
    CHECK(identify(QDir::toNativeSeparators(base), active).identity == root.identity);
    const auto listing = list(root, {}, active);
    CHECK(listing.entries.size() == 1 && listing.entries.front().directory && !listing.truncated);
    CHECK(contains(list(root, "子目录", active), "节录.md"));
    CHECK(read(root, "子目录/节录.md", digest, active).utf8 == text);
    CHECK(read(root, "子目录/节录.md", {}, active).sha256 == digest);
    CHECK(QDir().mkdir(base + "/empty"));
    CHECK(list(root, "empty", active).entries.isEmpty());
    write(base + "/empty/zero", {});
    CHECK(read(root, "empty/zero", {}, active).utf8.isEmpty());
    write(base + "/子目录/节录.md", "changed");
    rejected([&] { read(root, "子目录/节录.md", digest, active); }, ErrorCode::ConfigConflict);

    for (const auto& name : QStringList{"../selected-sibling/private.txt", "/private", "a/../private", "a//c",
            "C:/windows", "C:private", "x:stream", "dir\\file", "NUL.txt", "COM¹.log", "CONOUT$", "bad. ", "."})
        rejected([&] { read(root, name, {}, active); }, ErrorCode::InvalidArgument);
    for (const auto& path : QStringList{"\\\\?\\C:\\", "\\\\.\\pipe\\foo", "//localhost/mailslot/x", "D:relative", "../folder"})
        rejected([&] { identify(path, active); }, ErrorCode::InvalidArgument);
    auto changedIdentity = root;
    changedIdentity.identity += "x";
    rejected([&] { list(changedIdentity, {}, active); }, ErrorCode::ConfigConflict);
    const auto link = base + "/redirect";
    junction(link, outside);
    rejected([&] { identify(link, active); });
    rejected([&] { list(root, "redirect", active); });
    rejected([&] { read(root, "redirect/private.txt", {}, active); });
    CHECK(!contains(list(root, {}, active), "redirect"));
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(link.utf16())));
    const auto alias = base + "/hard.txt";
    const auto source = outside + "/private.txt";
    CHECK(CreateHardLinkW(reinterpret_cast<LPCWSTR>(alias.utf16()), reinterpret_cast<LPCWSTR>(source.utf16()), nullptr));
    rejected([&] { read(root, "hard.txt", {}, active); }, ErrorCode::InvalidArgument);

    write(base + "/binary", QByteArray("a\0b", 3));
    rejected([&] { read(root, "binary", {}, active); }, ErrorCode::InvalidArgument);
    write(base + "/invalid", QByteArray::fromHex("e29f"));
    rejected([&] { read(root, "invalid", {}, active); }, ErrorCode::InvalidArgument);
    QByteArray large(4 * 1024 * 1024, 'x');
    write(base + "/limit", large);
    CHECK(read(root, "limit", {}, active).utf8 == large);
    large.append('x');
    write(base + "/limit", large);
    rejected([&] { read(root, "limit", {}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { list(root, {}, [] { return true; }); }, ErrorCode::OperationCancelled);
    large.chop(1);
    write(base + "/limit", large);
    int polls = 0;
    bool pinned = false;
    CHECK(read(root, "limit", {}, [&] {
        if (++polls == 30) {
            const auto moved = base + "-unexpected";
            pinned = !MoveFileExW(reinterpret_cast<LPCWSTR>(base.utf16()),
                                  reinterpret_cast<LPCWSTR>(moved.utf16()), 0) &&
                     GetLastError() == ERROR_SHARING_VIOLATION;
        }
        return false;
    }).utf8 == large);
    CHECK(pinned);
    int chunks = 0;
    rejected([&] { read(root, "limit", {}, [&] { return ++chunks >= 20; }); }, ErrorCode::OperationCancelled);

    CHECK(QDir().mkdir(base + "/many"));
    for (int i = 0; i < 512; ++i) write(base + "/many/" + QString::number(i), {});
    auto many = list(root, "many", active);
    CHECK(many.entries.size() == 512 && !many.truncated);
    write(base + "/many/extra", {});
    many = list(root, "many", active);
    CHECK(many.entries.size() == 512 && many.truncated);
    int visits = 0;
    rejected([&] { list(root, "many", [&] { return ++visits >= 25; }); }, ErrorCode::OperationCancelled);

    CHECK(QDir().rename(base, base + "-old"));
    CHECK(QDir().mkdir(base));
    write(base + "/entry", "new identity");
    rejected([&] { read(root, "entry", {}, active); }, ErrorCode::ConfigConflict);
}

void searchTest()
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto base = temp.filePath("root");
    const auto outside = temp.filePath("outside");
    CHECK(QDir().mkpath(base + "/项目") && QDir().mkdir(outside));
    const QString file = QStringLiteral("项目/记录.md");
    write(base + '/' + file, QByteArray::fromHex("efbbbf") +
        QStringLiteral("标题\r\nAlpha 💡\r\n首字 alpha\n").toUtf8());
    write(base + "/other.txt", "parent ALPHA");
    write(base + "/binary", QByteArray("ALPHA\0bytes", 11));
    write(outside + "/outside.txt", "ALPHA private");
    const auto target = outside + "/outside.txt";
    const auto alias = base + "/hardlink.txt";
    CHECK(CreateHardLinkW(reinterpret_cast<LPCWSTR>(alias.utf16()), reinterpret_cast<LPCWSTR>(target.utf16()), nullptr));
    const auto redirect = base + "/redirect";
    junction(redirect, outside);

    const auto root = identify(base, active);
    const auto found = search(root, {}, "alpha", active);
    CHECK(found.matches.size() == 3 && !found.truncated && found.skippedFiles == 2);
    const auto narrow = search(root, "项目", "AlPhA", active);
    CHECK(narrow.matches.size() == 2 && !narrow.truncated);
    CHECK(narrow.matches[0].line == 2 && narrow.matches[0].relativeFile == file &&
          narrow.matches[0].excerpt == QStringLiteral("Alpha 💡"));
    CHECK(narrow.matches[1].line == 3 && narrow.matches[1].excerpt == QStringLiteral("首字 alpha"));
    CHECK(read(root, file, narrow.matches[0].sha256, active).sha256 == narrow.matches[1].sha256);
    write(base + '/' + file, "a different edit");
    rejected([&] { read(root, file, narrow.matches[0].sha256, active); }, ErrorCode::ConfigConflict);
    rejected([&] { search(root, "redirect", "alpha", active); });
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(redirect.utf16())));
    rejected([&] { search(root, "项目", "alpha\nbeta", active); }, ErrorCode::InvalidArgument);
    rejected([&] { search(root, "../outside", "alpha", active); }, ErrorCode::InvalidArgument);
    rejected([&] { search(root, {}, "alpha", [] { return true; }); }, ErrorCode::OperationCancelled);
    write(base + '/' + file, QByteArray("ALPHA\n").repeated(100));
    auto capped = search(root, "项目", "alpha", active);
    CHECK(capped.matches.size() == 100 && !capped.truncated);
    write(base + '/' + file, QByteArray("ALPHA\n").repeated(101));
    capped = search(root, "项目", "alpha", active);
    CHECK(capped.matches.size() == 100 && capped.truncated);
    auto wide = base + "/wide";
    CHECK(QDir().mkdir(wide));
    for (int i = 0; i < 520; ++i) write(wide + '/' + QString::number(i).rightJustified(4, '0'), {});
    write(wide + "/zz.txt", "Beyond the one-directory listing limit");
    const auto later = search(root, "wide", "listing limit", active);
    CHECK(later.matches.size() == 1 && later.matches.front().relativeFile == "wide/zz.txt" && !later.truncated);
    const auto budget = base + "/budget";
    CHECK(QDir().mkdir(budget));
    const QByteArray chunk(4 * 1024 * 1024, 'x');
    for (int i = 0; i < 9; ++i) write(budget + '/' + QString::number(i), chunk);
    CHECK(search(root, "budget", "text absent", active).truncated);
    CHECK(QDir().rename(base, base + "-old") && QDir().mkdir(base));
    rejected([&] { search(root, {}, "alpha", active); }, ErrorCode::ConfigConflict);
}

void reviewTest()
{
    namespace pr = plugin_runtime;
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto base = temp.filePath("workspace");
    CHECK(QDir().mkpath(base + "/chapter/.git"));
    write(base + "/chapter/.git/config", "excluded");
    write(base + "/outside.txt", "outside");
    write(base + "/chapter/edit.md", "first\nprevious\nlast\n");
    write(base + "/chapter/remove.md", "removed\n");
    write(base + "/chapter/empty.md", {});
    write(base + "/chapter/binary", QByteArray("a\0b", 3));
    write(base + "/chapter/eol", "LF only\n");
    write(base + "/chapter/many-lines", QByteArray("same\n").repeated(4097));
    const auto root = identify(base, active);
    CHECK(read(root, "chapter/edit.md", {}, active).utf8 == QByteArray("first\nprevious\nlast\n"));
    const auto before = capture(root, "chapter", active);
    CHECK(!before.incomplete && before.files.size() == 6);
    CHECK(QFile::remove(base + "/chapter/remove.md"));
    write(base + "/chapter/add.md", "added\n");
    write(base + "/chapter/empty.md", "new line\n");
    write(base + "/chapter/edit.md", "first\r\nreplacement\r\ninserted\r\nlast\r\n");
    write(base + "/chapter/eol", "LF only\r\n");
    write(base + "/chapter/many-lines", QByteArray("same\n").repeated(4097) + "changed\n");
    const auto after = capture(root, "chapter", active);
    const auto report = compare(before, after, active);
    const auto find = [](const WorkspaceReviewReport& result, const QString& path) {
        for (const auto& change : result.changes)
            if (change.relativeFile == path) return change;
        throw std::runtime_error("Missing tested change");
    };
    if (!report.incomplete || report.changes.size() != 6) {
        std::cerr << "incomplete=" << report.incomplete << ", changes=" << report.changes.size() << '\n';
        for (const auto& change : report.changes)
            std::cerr << change.relativeFile.toStdString() << ' ' << static_cast<int>(change.kind) << ' '
                      << change.added << ' ' << change.removed << '\n';
        throw std::runtime_error("Unexpected comparison coverage");
    }
    const auto edited = find(report, "chapter/edit.md");
    CHECK(edited.kind == WorkspaceReviewKind::Modified && edited.added == 2 && edited.removed == 1);
    CHECK(edited.lines.size() == 5 && edited.lines.front().before == 1 && edited.lines.front().after == 1 &&
          edited.lines.back().before == 3 && edited.lines.back().after == 4);
    CHECK(find(report, "chapter/add.md").kind == WorkspaceReviewKind::Added);
    CHECK(find(report, "chapter/remove.md").kind == WorkspaceReviewKind::Removed);
    const auto empty = find(report, "chapter/empty.md");
    CHECK(empty.kind == WorkspaceReviewKind::Modified && empty.added == 1 && empty.removed == 0);
    CHECK(find(report, "chapter/binary").kind == WorkspaceReviewKind::Unavailable);
    CHECK(find(report, "chapter/many-lines").kind == WorkspaceReviewKind::Unavailable);
    auto missing = before;
    missing.incomplete = true;
    CHECK(find(compare(missing, after, active), "chapter/add.md").kind == WorkspaceReviewKind::Unavailable);
    auto bad = before;
    bad.files.front().sha256 = QByteArray(64, '1');
    rejected([&] { compare(bad, after, active); }, pr::ErrorCode::InvalidArgument);
    rejected([&] { compare(before, capture(root, {}, active), active); }, pr::ErrorCode::InvalidArgument);
    rejected([&] { capture(root, "chapter/.git", active); }, pr::ErrorCode::InvalidArgument);
    rejected([&] { compare(before, after, [] { return true; }); }, pr::ErrorCode::OperationCancelled);
}

QByteArray imageBytes(const QImage& image, const char* format)
{
    QByteArray source;
    QBuffer buffer(&source);
    CHECK(buffer.open(QIODevice::WriteOnly) && image.save(&buffer, format, 100));
    return source;
}

void mediaTest()
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto base = temp.filePath("workspace");
    const auto outside = temp.filePath("outside");
    CHECK(QDir().mkdir(base) && QDir().mkdir(outside));
    const auto root = identify(base, active);
    QImage image(30, 20, QImage::Format_RGBA8888);
    const QColor color(220, 45, 70);
    image.fill(color);
    const auto sourcePath = base + "/picture";
    const auto firstPng = imageBytes(image, "png");
    for (const auto* format : {"png", "jpeg", "bmp", "webp"}) {
        const auto bytes = imageBytes(image, format);
        write(sourcePath, bytes);
        const auto preview = previewMedia(root, "picture", 0, {}, active);
        CHECK(preview.page == 0 && preview.pageCount == 1 && preview.mediaType == QString("image/") + format);
        CHECK(preview.sha256 == QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        const auto raster = QImage::fromData(preview.png, "png");
        CHECK(raster.size() == image.size());
        const auto sample = raster.pixelColor(15, 10);
        CHECK(sample.red() > 215 && sample.red() < 225 && sample.green() > 40 && sample.green() < 50 &&
              sample.blue() > 65 && sample.blue() < 75 && sample.alpha() == 255);
    }
    const auto gif = QByteArray::fromBase64("R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7");
    write(sourcePath, gif);
    const auto firstFrame = previewMedia(root, "picture", 0, {}, active);
    CHECK(firstFrame.mediaType == "image/gif" && firstFrame.pageCount == 1);
    CHECK(QImage::fromData(firstFrame.png, "png").size() == QSize(1, 1));
    rejected([&] { previewMedia(root, "picture", 0, QByteArray(64, 'a'), active); }, ErrorCode::ConfigConflict);
    rejected([&] { previewMedia(root, "picture", -1, {}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { previewMedia(root, "picture", 1, {}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { previewMedia(root, "picture", 1, firstFrame.sha256, active); }, ErrorCode::InvalidArgument);

    QImage wide(2400, 900, QImage::Format_RGBA8888);
    wide.fill(QColor(130, 180, 70, 144));
    wide.setText("Comment", "private decoder metadata");
    wide.setColorSpace(QColorSpace::DisplayP3);
    const auto converted = wide.convertedToColorSpace(QColorSpace::SRgb).pixelColor(0, 0);
    write(sourcePath, imageBytes(wide, "png"));
    const auto normalized = QImage::fromData(previewMedia(root, "picture", 0, {}, active).png, "png");
    CHECK(normalized.size() == QSize(maxWorkspaceMediaDimension, 600) && normalized.textKeys().isEmpty());
    const auto sample = normalized.pixelColor(10, 10);
    CHECK(std::abs(sample.red() - converted.red()) <= 3 && std::abs(sample.green() - converted.green()) <= 3 &&
          std::abs(sample.blue() - converted.blue()) <= 3 && sample.alpha() == 144);

    write(sourcePath, firstPng.left(15));
    rejected([&] { previewMedia(root, "picture", 0, {}, active); }, ErrorCode::InvalidArgument);
    write(sourcePath, "a plain text file with no supported image format");
    rejected([&] { previewMedia(root, "picture", 0, {}, active); }, ErrorCode::InvalidArgument);
    auto oversizedHeader = imageBytes(image, "bmp");
    oversizedHeader.replace(18, 8, QByteArray::fromHex("0020000000200000"));
    write(sourcePath, oversizedHeader);
    rejected([&] { previewMedia(root, "picture", 0, {}, active); }, ErrorCode::InvalidArgument);
    {
        QFile oversized(sourcePath);
        CHECK(oversized.open(QIODevice::WriteOnly) && oversized.resize(16 * 1024 * 1024 + 1));
    }
    rejected([&] { previewMedia(root, "picture", 0, {}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { previewMedia(root, "picture", 0, {}, [] { return true; }); }, ErrorCode::OperationCancelled);

    const auto target = outside + "/secret.png";
    write(target, firstPng);
    const auto redirect = base + "/redirect";
    junction(redirect, outside);
    rejected([&] { previewMedia(root, "redirect/secret.png", 0, {}, active); });
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(redirect.utf16())));
    const auto alias = base + "/hard.png";
    CHECK(CreateHardLinkW(reinterpret_cast<LPCWSTR>(alias.utf16()), reinterpret_cast<LPCWSTR>(target.utf16()), nullptr));
    rejected([&] { previewMedia(root, "hard.png", 0, {}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { previewMedia(root, "../outside/secret.png", 0, {}, active); }, ErrorCode::InvalidArgument);
    CHECK(QDir().rename(base, base + "-old") && QDir().mkdir(base));
    write(sourcePath, firstPng);
    rejected([&] { previewMedia(root, "picture", 0, {}, active); }, ErrorCode::ConfigConflict);
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "review") reviewTest();
        else if (argc == 2 && std::string_view(argv[1]) == "media") mediaTest();
        else { test(); searchTest(); }
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    catch (const plugin_runtime::ErrorInfo& e) { std::cerr << e.message << '\n'; return 1; }
    return 0;
}
