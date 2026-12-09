#include "service.hpp"
#include <loom_ai/workspace_files.hpp>
#include <loom_ai/workspace_media.hpp>
#include <loom_ai/workspace_query.hpp>
#include <loom_ai/workspace_search.hpp>
#include <loom_ai/workspace_review.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>
#include <stdexcept>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using Binding = pr::ServiceRef<WorkspaceFilesPort>;

void check(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

template<class F> void waitFor(F ready, const char* message)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 5000) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    check(ready(), message);
}

template<class T> auto resultOf(const pr::Task<T>& task)
{
    waitFor([&] { return task.isReady(); }, "runtime task did not settle");
    return task.tryResult();
}

struct Handle {
    HANDLE value;
    ~Handle() { close(); }
    void close()
    {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = nullptr;
    }
};

// A batch oplock acknowledges the worker's actual open attempt and holds it until release.
// This makes both the queue position and the in-flight stop observable without timing assumptions.
class ReadGate {
    Handle event_, file_;
    OVERLAPPED request_{};
public:
    explicit ReadGate(const QString& path)
        : event_{CreateEventW(nullptr, TRUE, FALSE, nullptr)},
          file_{CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED, nullptr)}
    {
        check(event_.value && file_.value != INVALID_HANDLE_VALUE, "cannot open temporary oplock fixture");
        request_.hEvent = event_.value;
        DWORD returned = 0;
        check(!DeviceIoControl(file_.value, FSCTL_REQUEST_BATCH_OPLOCK, nullptr, 0, nullptr, 0, &returned, &request_)
              && GetLastError() == ERROR_IO_PENDING, "temporary volume did not grant a batch oplock");
    }
    ReadGate(const ReadGate&) = delete;
    ReadGate& operator=(const ReadGate&) = delete;
    ~ReadGate() { release(); }
    void awaitReader() const
    {
        waitFor([&] { return WaitForSingleObject(event_.value, 0) == WAIT_OBJECT_0; }, "worker did not reach its open");
    }
    void release()
    {
        if (!file_.value) return;
        CancelIoEx(file_.value, &request_);
        DWORD returned = 0;
        GetOverlappedResult(file_.value, &request_, &returned, TRUE);
        file_.close();
    }
};

Binding findFiles(pr::Kernel& kernel)
{
    waitFor([&] { return kernel.services().find<WorkspaceFilesPort>({workspaceFilesKey}).hasValue(); }, "files service not published");
    return kernel.services().find<WorkspaceFilesPort>({workspaceFilesKey}).value();
}

WorkspaceRoot exercise(const Binding& ref, const QString& path, const QByteArray& bytes)
{
    auto root = std::make_shared<WorkspaceRoot>();
    check(resultOf(ref.invoke([&](auto& port) { return port.identify(path, {}, root); }))->hasValue(), "identify failed");
    check(root->path == path && !root->identity.isEmpty(), "invalid selected root");
    auto list = std::make_shared<WorkspaceListing>();
    check(resultOf(ref.invoke([&](auto& port) { return port.list(*root, {}, {}, list); }))->hasValue(), "list failed");
    check(!list->truncated && list->entries.size() == 1 && !list->entries.front().directory &&
          list->entries.front().name == "notes.md", "incorrect listing");
    const auto hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    auto out = std::make_shared<WorkspaceText>();
    check(resultOf(ref.invoke([&](auto& port) { return port.readText(*root, "notes.md", hash, {}, out); }))->hasValue(), "read failed");
    check(out->utf8 == bytes && out->sha256 == hash, "raw snapshot or digest changed");
    return *root;
}

void scenario()
{
    QTemporaryDir folder;
    check(folder.isValid(), "temporary root missing");
    const auto path = folder.filePath("notes.md");
    const auto bytes = QStringLiteral("测试资料\r\n").toUtf8();
    {
        QFile file(path);
        check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "cannot write test material");
    }
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    auto runtime = kernel.registerPlugin("files-test", activateFiles).value();
    auto instance = kernel.mount(runtime).value();
    check(resultOf(instance.whenActiveAfter())->hasValue(), "files plugin did not activate");
    const auto binding = findFiles(kernel);
    const auto root = exercise(binding, folder.path(), bytes);
    const auto review = kernel.services().find<WorkspaceReviewPort>({workspaceReviewKey}).value();
    const auto checkpoint = std::make_shared<WorkspaceReviewSnapshot>();
    check(resultOf(review.invoke([&](auto& port) { return port.capture(root, {}, {}, checkpoint); }))->hasValue(),
          "capture did not settle");
    check(checkpoint->files.size() == 1 && checkpoint->files.front().utf8 == bytes, "capture changed source bytes");
    const auto report = std::make_shared<WorkspaceReviewReport>();
    check(resultOf(review.invoke([&](auto& port) { return port.compare(*checkpoint, *checkpoint, {}, report); }))->hasValue() &&
          report->changes.isEmpty() && !report->incomplete, "unchanged review did not settle");
    const auto search = kernel.services().find<WorkspaceSearchPort>({workspaceSearchKey}).value();
    const auto results = std::make_shared<WorkspaceMatches>();
    check(resultOf(search.invoke([&](auto& port) {
        return port.search(root, {}, QStringLiteral("资料"), {}, results);
    }))->hasValue(), "search did not settle");
    check(results->matches.size() == 1 && results->matches.front().relativeFile == "notes.md" &&
          results->matches.front().line == 1 && results->matches.front().excerpt == QString::fromUtf8(bytes).trimmed(),
          "search did not return the verified first line");
    const auto advanced = kernel.services().find<WorkspaceQueryPort>({workspaceQueryKey}).value();
    const auto advancedResult = std::make_shared<WorkspaceQueryResult>();
    const auto query = [&](WorkspaceQuerySpec spec, pr::CancellationToken cancel) {
        return advanced.invoke([root, spec, cancel, advancedResult](auto& port) {
            return port.query(root, {}, spec, cancel, advancedResult);
        });
    };
    const WorkspaceQuerySpec glob{WorkspaceQueryKind::Glob, "*.md", {}};
    const WorkspaceQuerySpec regex{WorkspaceQueryKind::Regex, QStringLiteral("^测试资.$"), "*.md"};
    check(resultOf(query(glob, {}))->hasValue() && advancedResult->matches.isEmpty() && advancedResult->paths.size() == 1 &&
          advancedResult->paths.front().relativeFile == "notes.md", "path query returned an invalid result");
    check(resultOf(query(regex, {}))->hasValue() && advancedResult->paths.isEmpty() && advancedResult->matches.size() == 1 &&
          advancedResult->matches.front().column == 0 && advancedResult->matches.front().length == 4 &&
          advancedResult->matches.front().match.sha256 == results->matches.front().sha256, "regex query lost the verified range");
    const auto media = kernel.services().find<WorkspaceMediaPort>({workspaceMediaKey}).value();
    const auto imagePath = folder.filePath("picture.png");
    QImage expectedImage(14, 9, QImage::Format_RGB32);
    expectedImage.fill(QColor(10, 80, 170));
    check(expectedImage.save(imagePath, "png"), "cannot write image fixture");
    const auto image = std::make_shared<WorkspaceMediaPreview>();
    const auto render = [&](QByteArray sha, pr::CancellationToken cancel, std::shared_ptr<WorkspaceMediaPreview> output) {
        return media.invoke([root, sha, cancel, output](auto& port) { return port.render(root, "picture.png", 0, sha, cancel, output); });
    };
    check(resultOf(render({}, {}, image))->hasValue(), "media preview did not settle");
    const auto raster = QImage::fromData(image->png, "png");
    check(image->mediaType == "image/png" && image->page == 0 && image->pageCount == 1 &&
          image->sha256.size() == 64 && raster.size() == expectedImage.size() &&
          raster.pixelColor(7, 4) == expectedImage.pixelColor(7, 4), "media service returned incorrect pixels or identity");
    expectedImage.fill(QColor(105, 4, 14));
    check(expectedImage.save(imagePath, "png"), "cannot modify image fixture");
    const auto changedOutput = std::make_shared<WorkspaceMediaPreview>();
    const auto changed = resultOf(render(image->sha256, {}, changedOutput));
    check(!changed->hasValue() && changed->error().code == pr::ErrorCode::ConfigConflict &&
          changedOutput->png.isEmpty(), "stale media request published output");
    auto out = std::make_shared<WorkspaceText>();
    const auto read = [&] { return binding.invoke([&](auto& port) { return port.readText(root, "notes.md", {}, {}, out); }); };
    {
        ReadGate gate(path);
        auto first = read();
        gate.awaitReader();
        pr::CancellationSource cancel;
        const auto queued = render({}, cancel.token(), changedOutput);
        const auto queuedSearch = search.invoke([&](auto& port) { return port.search(root, {}, "notes", cancel.token(), results); });
        const auto queuedQuery = query(glob, cancel.token());
        check(!queued.isReady() && !queuedSearch.isReady() && !queuedQuery.isReady() && !first.isReady(),
              "queued requests were not admitted behind the active read");
        cancel.requestCancel();
        gate.release();
        check(resultOf(first)->hasValue() && out->utf8 == bytes, "queued cancellation affected the active read");
        const auto rejected = resultOf(queued);
        check(!rejected->hasValue() && rejected->error().code == pr::ErrorCode::OperationCancelled && changedOutput->png.isEmpty(),
              "cancelled queued media request published output");
        const auto rejectedSearch = resultOf(queuedSearch);
        check(!rejectedSearch->hasValue() && rejectedSearch->error().code == pr::ErrorCode::OperationCancelled &&
              results->matches.size() == 1, "cancelled queued search request published output");
        const auto rejectedQuery = resultOf(queuedQuery);
        check(!rejectedQuery->hasValue() && rejectedQuery->error().code == pr::ErrorCode::OperationCancelled &&
              advancedResult->matches.size() == 1 && advancedResult->paths.isEmpty(), "cancelled query published output");
    }
    {
        ReadGate gate(path);
        *out = {};
        auto inFlight = read();
        gate.awaitReader();
        auto queuedOut = std::make_shared<WorkspaceText>();
        auto queued = binding.invoke([&](auto& port) { return port.readText(root, "notes.md", {}, {}, queuedOut); });
        auto stopped = instance.stop();
        waitFor([&] { return !kernel.services().find<WorkspaceFilesPort>({workspaceFilesKey}).hasValue(); }, "retiring service still available");
        check(!kernel.services().find<WorkspaceMediaPort>({workspaceMediaKey}).hasValue(), "retiring media service still available");
        check(!kernel.services().find<WorkspaceQueryPort>({workspaceQueryKey}).hasValue(), "retiring query service still available");
        check(!stopped.isReady() && !inFlight.isReady(), "retirement passed outstanding native IO");
        gate.release();
        check(resultOf(stopped)->hasValue(), "plugin did not drain");
        check(inFlight.isReady() && queued.isReady(), "stop completed before request settlement");
        const auto activeResult = resultOf(inFlight);
        const auto queuedResult = resultOf(queued);
        check(!activeResult->hasValue() && activeResult->error().code == pr::ErrorCode::OperationCancelled &&
              !queuedResult->hasValue() && queuedResult->error().code == pr::ErrorCode::OperationCancelled &&
              out->utf8.isEmpty() && queuedOut->utf8.isEmpty(), "retired requests published output");
    }
    auto replacement = kernel.mount(runtime).value();
    check(resultOf(replacement.whenActiveAfter())->hasValue(), "second activation failed");
    const auto next = findFiles(kernel);
    check(!resultOf(read())->hasValue(), "old binding acquired the replacement");
    check(!resultOf(render({}, {}, changedOutput))->hasValue(), "old media binding acquired the replacement");
    check(!resultOf(query(glob, {}))->hasValue(), "old query binding acquired the replacement");
    check(QFile::remove(imagePath), "cannot remove image fixture");
    check(exercise(next, folder.path(), bytes).identity == root.identity, "restarted plugin lost on-disk root identity");
    check(resultOf(replacement.stop())->hasValue(), "second plugin stop failed");
    const auto closed = resultOf(kernel.close());
    check(closed->hasValue() && closed->value().quiescent, "kernel has outstanding work");
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { scenario(); return 0; }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
