#include "files.hpp"
#include <QBuffer>
#include <QColorSpace>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QTemporaryDir>
#include <algorithm>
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

void queryTest()
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto base = temp.filePath("selected");
    const auto outside = temp.filePath("outside");
    CHECK(QDir().mkpath(base + "/scope/.git/info") && QDir().mkpath(base + "/scope/src/deep") && QDir().mkdir(outside));
    const auto root = identify(base, active);
    const auto scope = base + "/scope/";
    write(base + "/outer.ts", "Token777\n");
    write(base + "/.ignore", "*\n");
    write(outside + "/escape.ts", "Token222\n");
    write(scope + ".gitignore", "git-drop.tsx\nrestored.tsx\n");
    write(scope + ".ignore", "local-drop.tsx\nnested-keep.tsx\n!restored.tsx\n");
    write(scope + ".rgignore", "rg-drop.tsx\n");
    write(scope + ".git/info/exclude", "info-drop.tsx\n");
    write(scope + ".git/config.tsx", "Token555\n");
    write(scope + "src/.ignore", "!nested-keep.tsx\n!rg-drop.tsx\n");
    for (const auto& name : QStringList{"git-drop.tsx", "local-drop.tsx", "rg-drop.tsx", "info-drop.tsx", "restored.tsx", "nested-keep.tsx"})
        write(scope + "src/" + name, "Token111\n");
    write(scope + "src/.shadow.tsx", "Token111\n");
    write(scope + "src/deep/alt.txt", "Token111\n");
    write(scope + "src/invalid.tsx", QByteArray::fromHex("ff00"));
    const auto raw = QByteArray::fromHex("efbbbf") + QStringLiteral("Heading\r\né🌳Token123\r\n\r\n").toUtf8();
    write(scope + "src/deep/sample.tsx", raw);
    const auto stamp = [&](const QString& name, qint64 msecs) {
        QFile file(scope + name);
        CHECK(file.open(QIODevice::ReadWrite));
        CHECK(file.setFileTime(QDateTime::fromMSecsSinceEpoch(msecs, Qt::UTC), QFileDevice::FileModificationTime));
    };
    constexpr qint64 early = 1111111111000LL;
    constexpr qint64 later = 1222222222000LL;
    stamp("src/deep/sample.tsx", early);
    stamp("src/.shadow.tsx", later);
    const auto link = scope + "src/redirect";
    junction(link, outside);
    const auto hardlink = scope + "src/alias.tsx";
    CHECK(CreateHardLinkW(reinterpret_cast<const LPCWSTR>(hardlink.utf16()),
                          reinterpret_cast<const LPCWSTR>(temp.filePath("outside/escape.ts").utf16()), nullptr));

    const WorkspaceQuerySpec glob{WorkspaceQueryKind::Glob, "src/**/*.{ts,tsx}", {}};
    auto paths = query(root, "scope", glob, active);
    const auto names = [](const WorkspaceQueryResult& result) {
        QSet<QString> out;
        for (const auto& hit : result.paths) out.insert(hit.relativeFile);
        for (const auto& hit : result.matches) out.insert(hit.match.relativeFile);
        return out;
    };
    CHECK(paths.paths.size() == 9 && paths.matches.isEmpty());
    CHECK(paths.paths[0].relativeFile == "scope/src/deep/sample.tsx" && paths.paths[0].modifiedUtcMilliseconds == early);
    CHECK(paths.paths[1].relativeFile == "scope/src/.shadow.tsx" && paths.paths[1].modifiedUtcMilliseconds == later);
    CHECK((names(query(root, "scope", {WorkspaceQueryKind::Glob, "*.ts", {}}, active)) == QSet<QString>{}));
    CHECK(query(root, "scope/.git", {WorkspaceQueryKind::Glob, "**/*", {}}, active).paths.isEmpty());

    const WorkspaceQuerySpec regular{WorkspaceQueryKind::Regex, "Token[0-9]+$", {}};
    auto matches = query(root, "scope", regular, active);
    CHECK(matches.paths.isEmpty() && matches.skippedFiles == 2 && !matches.truncated);
    CHECK((names(matches) == QSet<QString>{"scope/src/deep/sample.tsx", "scope/src/deep/alt.txt",
        "scope/src/restored.tsx", "scope/src/nested-keep.tsx"}));
    const auto found = std::find_if(matches.matches.cbegin(), matches.matches.cend(), [](const auto& hit) {
        return hit.match.relativeFile == "scope/src/deep/sample.tsx";
    });
    CHECK(found != matches.matches.cend() && found->match.line == 2 && found->column == 3 && found->length == 8);
    CHECK(found->match.sha256 == QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex());
    const auto zero = query(root, "scope/src/deep", {WorkspaceQueryKind::Regex, "^$", "*.tsx"}, active);
    CHECK(zero.matches.size() == 1 && zero.matches.front().match.line == 3 && zero.matches.front().column == 0 &&
          zero.matches.front().length == 0);
    const auto space = query(root, "scope/src/deep", {WorkspaceQueryKind::Regex, " ", "*.tsx"}, active);
    CHECK(space.matches.isEmpty());
    const auto included = query(root, "scope", {WorkspaceQueryKind::Regex, "Token[0-9]+$", "*.{ts,tsx}"}, active);
    CHECK(included.matches.size() == 8 && names(included).contains("scope/src/.shadow.tsx") &&
          names(included).contains("scope/src/git-drop.tsx") && !names(included).contains("scope/src/deep/alt.txt"));

    rejected([&] { query(root, "scope", {WorkspaceQueryKind::Regex, "[", {}}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { query(root, "scope", {WorkspaceQueryKind::Regex, ".", "!*.tsx"}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { query(root, "scope", {WorkspaceQueryKind::Regex, ".", "*.ts,*.tsx"}, active); }, ErrorCode::InvalidArgument);
    rejected([&] { query(root, "../outside", glob, active); }, ErrorCode::InvalidArgument);
    rejected([&] { query(root, "scope/src/redirect", regular, active); });
    int polls = 0;
    rejected([&] { query(root, "scope", regular, [&] { return ++polls > 30; }); }, ErrorCode::OperationCancelled);
    CHECK(RemoveDirectoryW(reinterpret_cast<const LPCWSTR>(link.utf16())));

    CHECK(QDir().mkdir(base + "/partial"));
    write(base + "/partial/.ignore", "first.tsx\ninvalid\\\nlater.tsx\n");
    write(base + "/partial/first.tsx", "Token111\n");
    write(base + "/partial/later.tsx", "Token222\n");
    write(base + "/partial/kept.tsx", "Token333\n");
    const auto partial = query(root, "partial", regular, active);
    CHECK(partial.truncated && partial.matches.size() == 1 && partial.matches.front().match.relativeFile == "partial/kept.tsx");

    CHECK(QDir().mkdir(base + "/bulk"));
    for (int i = 0; i < 103; ++i) {
        const auto name = "bulk/" + QString("%1").arg(i, 3, 10, QChar('0')) + ".txt";
        QFile item(base + '/' + name);
        CHECK(item.open(QIODevice::WriteOnly));
        CHECK(item.setFileTime(QDateTime::fromMSecsSinceEpoch(later - i * 1000, Qt::UTC), QFileDevice::FileModificationTime));
    }
    const auto capped = query(root, "bulk", {WorkspaceQueryKind::Glob, "*.txt", {}}, active);
    CHECK(capped.truncated && capped.paths.size() == maxWorkspaceQueryMatches);
    CHECK(capped.paths.front().relativeFile == "bulk/102.txt" && capped.paths.back().relativeFile == "bulk/003.txt");
    CHECK(QDir().rename(base, base + "-old") && QDir().mkdir(base));
    rejected([&] { query(root, {}, glob, active); }, ErrorCode::ConfigConflict);
}

void queryReferenceTest(const QString& executable)
{
    QTemporaryDir temporary;
    CHECK(temporary.isValid());
    const auto base = temporary.path();
    CHECK(QDir().mkpath(base + "/src/deep") && QDir().mkpath(base + "/.git/info"));
    write(base + "/.git/info/exclude", "ignored.tsx\n");
    write(base + "/.gitignore", "same.ts\n");
    write(base + "/.ignore", "!same.ts\n");
    write(base + "/.rgignore", "same.ts\n");
    write(base + "/.git/info/config.tsx", "Token333\n");
    const QStringList paths{"src/deep/main.tsx", "src/.hidden.tsx", "src/same.ts", "src/ignored.tsx", "src/extra.txt"};
    qint64 times = 1320000000000LL;
    for (const auto& relative : paths) {
        const auto file = base + '/' + relative;
        write(file, QStringLiteral("é🌳Token123\n").toUtf8());
        QFile stamp(file);
        CHECK(stamp.open(QIODevice::ReadWrite));
        CHECK(stamp.setFileTime(QDateTime::fromMSecsSinceEpoch(times, Qt::UTC), QFileDevice::FileModificationTime));
        times += 3000;
    }
    const auto root = identify(base, active);
    auto ripgrep = [&](const QStringList& arguments) {
        QProcess process;
        process.setWorkingDirectory(base);
        auto env = QProcessEnvironment::systemEnvironment();
        env.remove("RIPGREP_CONFIG_PATH");
        process.setProcessEnvironment(env);
        process.start(executable, arguments + QStringList{"--", "."});
        if (!process.waitForFinished(10000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
            throw std::runtime_error("ripgrep reference failed: " + process.errorString().toStdString() +
                                     process.readAllStandardError().toStdString());
        return QString::fromUtf8(process.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
    };
    const auto normalized = [](QString path) {
        path = QDir::fromNativeSeparators(path);
        return path.startsWith("./") ? path.mid(2) : path;
    };
    QStringList globArgs{"--files", "--glob=**/*.{ts,tsx}", "--sort=modified", "--no-ignore", "--hidden"};
    for (const auto& vcs : QStringList{".git", ".svn", ".hg", ".bzr", ".jj", ".sl"})
        globArgs << "--glob=!**/" + vcs << "--glob=!**/" + vcs + "/**";
    auto oraclePaths = ripgrep(globArgs);
    for (auto& path : oraclePaths) path = normalized(path.trimmed());
    const auto glob = query(root, {}, {WorkspaceQueryKind::Glob, "**/*.{ts,tsx}", {}}, active);
    QStringList actualPaths;
    for (const auto& hit : glob.paths) actualPaths.append(hit.relativeFile);
    CHECK(actualPaths == oraclePaths && !glob.truncated);

    for (const auto& include : QStringList{QString{}, "*.{ts,tsx}"}) {
        QStringList grepArgs{"--json", "--regexp=Token[0-9]+$", "--no-ignore-parent", "--no-ignore-global"};
        if (!include.isEmpty()) grepArgs.append("--glob=" + include);
        QSet<QString> oracleMatches;
        for (const auto& event : ripgrep(grepArgs)) {
            const auto row = QJsonDocument::fromJson(event.toUtf8()).object();
            if (row.value("type").toString() != "match") continue;
            const auto match = row.value("data").toObject();
            const auto first = match.value("submatches").toArray().at(0).toObject();
            CHECK(first.value("start").toInt() == 6 && first.value("end").toInt() == 14);
            oracleMatches.insert(normalized(match.value("path").toObject().value("text").toString()));
        }
        const auto grep = query(root, {}, {WorkspaceQueryKind::Regex, "Token[0-9]+$", include}, active);
        QSet<QString> actualMatches;
        for (const auto& hit : grep.matches) {
            CHECK(hit.match.line == 1 && hit.column == 3 && hit.length == 8);
            actualMatches.insert(hit.match.relativeFile);
        }
        CHECK(!oracleMatches.isEmpty() && actualMatches == oracleMatches && !grep.truncated);
    }
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "review") reviewTest();
        else if (argc == 2 && std::string_view(argv[1]) == "media") mediaTest();
        else if (argc == 2 && std::string_view(argv[1]) == "query") {
            queryTest();
            const auto oracle = qEnvironmentVariable("LOOM_AI_RG_REFERENCE");
            if (!oracle.isEmpty()) queryReferenceTest(oracle);
        }
        else { test(); searchTest(); }
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    catch (const plugin_runtime::ErrorInfo& e) { std::cerr << e.message << '\n'; return 1; }
    return 0;
}
