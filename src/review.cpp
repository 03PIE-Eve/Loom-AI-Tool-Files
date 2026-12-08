#include "files.hpp"
#include <QtCore>
#include <diff_match_patch.h>
#include <algorithm>
#include <optional>

namespace files {
namespace {
constexpr int maxFiles = 512;
constexpr int maxFileBytes = 256 * 1024;
constexpr qint64 maxSnapshotBytes = 8 * 1024 * 1024;
constexpr int maxLines = 4096;
constexpr int maxPreviewBytes = 2 * 1024 * 1024;
constexpr int maxPreviewLines = 240;
constexpr int maxLineChars = 1000;
constexpr int contextLines = 3;
constexpr int maxDiffTimeMs = 1500;

namespace pr = plugin_runtime;

[[noreturn]] void reject()
{
    throw pr::makeError(pr::ErrorCode::InvalidArgument, "Invalid file comparison snapshot");
}

void checkCancellation(const Cancelled& cancelled)
{
    if (cancelled()) throw pr::makeError(pr::ErrorCode::OperationCancelled, "Workspace review cancelled");
}

bool allowed(const QString& path)
{
    if (path.isEmpty() || path.size() > 32767 || path.contains('\\') || path.contains(':')) return false;
    const auto parts = path.split('/');
    for (const auto& part : parts) {
        if (part.isEmpty() || part.size() > 255 || part == "." || part == ".." ||
            part.compare(QStringLiteral(".git"), Qt::CaseInsensitive) == 0)
            return false;
        for (const auto ch : part)
            if (ch.unicode() < 32) return false;
    }
    return true;
}

struct Sides {
    const WorkspaceReviewFile* before = nullptr;
    const WorkspaceReviewFile* after = nullptr;
};

void indexSnapshot(QMap<QString, Sides>& files, const WorkspaceReviewSnapshot& snapshot, bool earlier,
                   const Cancelled& cancelled)
{
    if (snapshot.files.size() > maxFiles) reject();
    qint64 total = 0;
    const auto prefix = snapshot.relativeDirectory.isEmpty() ? QString{} : snapshot.relativeDirectory + '/';
    for (const auto& file : snapshot.files) {
        checkCancellation(cancelled);
        if (!allowed(file.relativeFile) || !file.relativeFile.startsWith(prefix) || file.relativeFile.size() <= prefix.size() ||
            file.utf8.size() > maxFileBytes || (total += file.utf8.size()) > maxSnapshotBytes) reject();
        if (file.sha256.isEmpty()) {
            if (!file.utf8.isEmpty()) reject();
        } else if (file.sha256 != QCryptographicHash::hash(file.utf8, QCryptographicHash::Sha256).toHex()) {
            reject();
        }
        auto& sides = files[file.relativeFile];
        auto*& selected = earlier ? sides.before : sides.after;
        if (selected) reject();
        selected = &file;
    }
}

// A single QChar is a line number in the dictionary given to the existing
// Diff Match Patch algorithm. The largest allowed code point is below surrogates.
class LineDictionary {
public:
    std::optional<QString> encode(const WorkspaceReviewFile* file, const Cancelled& cancelled)
    {
        if (!file) return QStringLiteral("");
        auto bytes = file->utf8;
        if (bytes.startsWith("\xef\xbb\xbf")) bytes.remove(0, 3);
        const auto decoded = QString::fromUtf8(bytes);
        if (decoded.toUtf8() != bytes || decoded.contains(QChar::Null)) return {};
        QString encoded = QStringLiteral("");
        for (int start = 0; start < decoded.size();) {
            if (encoded.size() == maxLines) return {};
            checkCancellation(cancelled);
            const auto newline = decoded.indexOf('\n', start);
            const auto end = newline < 0 ? decoded.size() : newline + 1;
            auto line = decoded.mid(start, end - start);
            if (line.endsWith("\r\n")) line.remove(line.size() - 2, 1);
            auto id = ids_.value(line, 0);
            if (!id) {
                lines_.append(line);
                id = static_cast<ushort>(lines_.size());
                ids_.insert(line, id);
            }
            encoded.append(QChar(id));
            start = end;
        }
        return encoded;
    }

    QString line(QChar key) const
    {
        auto value = lines_.at(key.unicode() - 1);
        if (value.endsWith('\n')) value.chop(1);
        return value;
    }

private:
    QStringList lines_;
    QHash<QString, ushort> ids_;
};

void preview(const QVector<WorkspaceReviewLine>& rows, WorkspaceReviewChange& change, int& budget)
{
    QBitArray selected(rows.size());
    for (int i = 0; i < rows.size(); ++i) {
        if (rows[i].before && rows[i].after) continue;
        selected.fill(true, std::max(0, i - contextLines), std::min(rows.size(), i + contextLines + 1));
    }
    for (int i = 0; i < rows.size(); ++i) {
        if (!selected.testBit(i)) continue;
        auto row = rows.at(i);
        if (row.text.size() > maxLineChars) {
            const auto limit = maxLineChars - int(row.text.at(maxLineChars).isLowSurrogate());
            row.text.truncate(limit);
            change.previewTruncated = true;
        }
        const auto size = row.text.toUtf8().size() + 16;
        if (change.lines.size() == maxPreviewLines || size > budget) {
            change.previewTruncated = true;
            break;
        }
        budget -= size;
        change.lines.append(std::move(row));
    }
}

bool difference(const Sides& sides, const Cancelled& cancelled, WorkspaceReviewChange& change, int& budget)
{
    LineDictionary text;
    const auto before = text.encode(sides.before, cancelled);
    const auto after = text.encode(sides.after, cancelled);
    if (!before || !after) return false;
    diff_match_patch engine;
    // The line budget bounds this single comparison. Compute the full script
    // so a library timeout cannot silently turn a partial script into counts.
    engine.Diff_Timeout = 0;
    QList<Diff> patches;
    try {
        patches = engine.diff_main(*before, *after, false);
    } catch (const char*) {
        return false;
    }
    int oldLine = 0, newLine = 0;
    QVector<WorkspaceReviewLine> rows;
    for (const auto& patch : patches) {
        checkCancellation(cancelled);
        for (const auto ch : patch.text) {
            const auto from = patch.operation == INSERT ? 0 : ++oldLine;
            const auto to = patch.operation == DELETE ? 0 : ++newLine;
            change.added += !from;
            change.removed += !to;
            rows.append({text.line(ch), from, to});
        }
    }
    preview(rows, change, budget);
    return true;
}
}

WorkspaceReviewReport compare(const WorkspaceReviewSnapshot& before, const WorkspaceReviewSnapshot& after,
                              const Cancelled& cancelled)
{
    if (before.root.identity.isEmpty() || before.root.path.isEmpty() || before.root.path != after.root.path ||
        before.root.identity != after.root.identity || before.relativeDirectory != after.relativeDirectory ||
        (!before.relativeDirectory.isEmpty() && !allowed(before.relativeDirectory))) reject();
    QMap<QString, Sides> files;
    indexSnapshot(files, before, true, cancelled);
    indexSnapshot(files, after, false, cancelled);
    WorkspaceReviewReport report{{}, before.incomplete || after.incomplete};
    QElapsedTimer timer;
    timer.start();
    int budget = maxPreviewBytes;
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        checkCancellation(cancelled);
        const auto& pair = it.value();
        const auto oldSha = pair.before ? pair.before->sha256 : QByteArray{};
        const auto newSha = pair.after ? pair.after->sha256 : QByteArray{};
        if (!oldSha.isEmpty() && oldSha == newSha) continue;
        if (report.changes.size() == maxFiles) { report.incomplete = true; break; }
        WorkspaceReviewChange change{it.key()};
        const bool knownBefore = pair.before ? !oldSha.isEmpty() : !before.incomplete;
        const bool knownAfter = pair.after ? !newSha.isEmpty() : !after.incomplete;
        if (knownBefore && knownAfter && timer.elapsed() < maxDiffTimeMs && difference(pair, cancelled, change, budget)) {
            if (pair.before && pair.after && !change.added && !change.removed) continue;
            change.kind = pair.before ? (pair.after ? WorkspaceReviewKind::Modified : WorkspaceReviewKind::Removed)
                                      : WorkspaceReviewKind::Added;
        } else {
            report.incomplete = true;
        }
        report.changes.append(std::move(change));
    }
    return report;
}
}
