#include "installed_chat.hpp"
#include "installed_files.hpp"

#include <loom_ai/workspace_browser.hpp>
#include <loom_ai/workspace_media.hpp>
#include <loom_ai/workspace_review.hpp>
#include <loom_ai/workspace_search.hpp>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPainter>
#include <QPdfWriter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QStandardPaths>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTreeWidget>
#include <iostream>
#include <iterator>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
using namespace loom_ai::ports;
const auto llm = QStringLiteral("org.loom.ai.llm");
const auto files = QStringLiteral("org.loom.ai.tool.files");
const auto workspace = QStringLiteral("Files pane regression");
const auto approved = QStringLiteral("north/approved.md");
const auto historyMarker = QStringLiteral("FILES_PANE_HISTORY_BEFORE_UPGRADE");
const auto number = QStringLiteral("74021963");
const auto llmDll = QStringLiteral("loom_ai_llm.dll");
const auto filesDll = QStringLiteral("loom_ai_tool_files.dll");
const QColor red(221, 39, 49), green(32, 159, 75), blue(25, 67, 199);

template<class T> T* field(QWidget& panel, const char* name)
{
    auto* child = panel.findChild<T*>(QString::fromLatin1(name));
    verify(child != nullptr, name);
    return child;
}

QWidget* visiblePanel(InstalledHost& host)
{
    QWidget* active = nullptr;
    for (auto* panel : host.chat()->findChildren<QWidget*>("loomAiFilePanel")) {
        if (panel->isHidden() || !panel->isVisible()) continue;
        verify(!active, "Loom displayed both browser providers");
        active = panel;
    }
    return active;
}

QString moduleOf(const QWidget& panel)
{
    HMODULE module = nullptr;
    verify(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(panel.metaObject()), &module) != 0, "could not identify the panel's implementing DLL");
    wchar_t path[32768];
    const auto length = GetModuleFileNameW(module, path, DWORD(std::size(path)));
    verify(length > 0 && length < std::size(path), "could not locate the panel's implementing DLL");
    return QFileInfo(QString::fromWCharArray(path, int(length))).fileName();
}

QWidget& openPanel(InstalledHost& host, const QString& origin)
{
    auto* browse = control<QPushButton>(host, "loomAiBrowseFiles");
    until([&] { return browse->isVisible() && browse->isEnabled(); }, "workspace browser command was not available");
    if (!visiblePanel(host)) browse->click();
    until([&] { return visiblePanel(host) && moduleOf(*visiblePanel(host)) == origin; },
          "the visible workspace browser came from the wrong plugin");
    return *visiblePanel(host);
}

void select(QWidget& panel, const QString& name)
{
    auto* tree = field<QTreeWidget>(panel, "loomAiFileTree");
    QList<QTreeWidgetItem*> found;
    until([&] {
        found = tree->findItems(name, Qt::MatchExactly | Qt::MatchRecursive);
        return found.size() == 1;
    }, "the selected workspace did not list the fixture file or folder");
    tree->setCurrentItem(found.first());
    found.first()->setExpanded(true);
}

QPlainTextEdit& expectText(QWidget& panel, const QString& fragment)
{
    auto* preview = field<QPlainTextEdit>(panel, "loomAiFilePreview");
    until([&] { return preview->isVisible() && preview->toPlainText().contains(fragment); }, "local text preview did not settle");
    return *preview;
}

void query(QWidget& panel, const QString& mode, const QString& pattern, const QString& expected)
{
    auto* modes = field<QComboBox>(panel, "loomAiFileSearchMode");
    const auto index = modes->findData(mode);
    verify(index >= 0, "Files did not expose the requested query mode");
    modes->setCurrentIndex(index);
    auto* scope = field<QComboBox>(panel, "loomAiFileSearchScope");
    until([&] { return scope->itemText(1).contains("north"); }, "query did not receive the selected subtree");
    scope->setCurrentIndex(1);
    if (mode == "regex") field<QLineEdit>(panel, "loomAiFileSearchInclude")->setText("**/*.md");
    field<QLineEdit>(panel, "loomAiFileSearchQuery")->setText(pattern);
    auto* find = field<QPushButton>(panel, "loomAiRunFileSearch");
    until([&] { return find->isEnabled(); }, "query could not start");
    find->click();
    auto* hits = field<QListWidget>(panel, "loomAiFileSearchHits");
    until([&] {
        if (!hits->isVisible() || hits->count() != 1) return false;
        const auto text = hits->item(0)->text();
        return mode == "glob" ? text == expected : text.startsWith(expected + "  ");
    }, "scoped query returned different paths or file lines");
    hits->setCurrentRow(0);
    field<QPushButton>(panel, "loomAiOpenFileHit")->click();
}

void makeMedia(const QDir& root)
{
    QImage image(96, 48, QImage::Format_RGB32);
    image.fill(red);
    verify(image.save(root.filePath("swatch.png"), "PNG"), "could not write the isolated image fixture");
    QPdfWriter pdf(root.filePath("pages.pdf"));
    pdf.setResolution(72);
    verify(pdf.setPageSize(QPageSize(QSizeF(120, 70), QPageSize::Point)), "could not size the isolated PDF fixture");
    QPainter painter(&pdf);
    verify(painter.isActive(), "could not initialize the isolated PDF fixture");
    painter.fillRect(painter.viewport(), green);
    verify(pdf.newPage(), "could not write the second PDF page");
    painter.fillRect(painter.viewport(), blue);
}

void expectMedia(QWidget& panel, QColor expected)
{
    const auto* view = field<QLabel>(panel, "loomAiMediaImage");
    until([&] {
        if (!view->isVisible()) return false;
        const auto image = view->pixmap(Qt::ReturnByValue).toImage();
        if (image.isNull()) return false;
        const auto actual = image.pixelColor(image.width() / 2, image.height() / 2);
        return qAbs(actual.red() - expected.red()) + qAbs(actual.green() - expected.green()) +
            qAbs(actual.blue() - expected.blue()) < 40;
    }, "media did not display the expected pixels");
    verify(!field<QPushButton>(panel, "loomAiAttachWorkspaceFile")->isEnabled(), "a media preview produced a text attachment");
}

void verifyBrowser(InstalledHost& host, QWidget& panel, const QDir& evidence)
{
    select(panel, "north");
    query(panel, "glob", "**/*.md", approved);
    auto& preview = expectText(panel, number);
    verify(!preview.textCursor().hasSelection(), "opening a glob path selected a stale match");
    query(panel, "regex", "PaneCode[0-9]+", approved + QStringLiteral(" · 第 3 行"));
    until([&] {
        const auto cursor = preview.textCursor();
        return cursor.blockNumber() == 2 && cursor.selectionStart() == cursor.block().position() + 3 &&
               cursor.selectedText() == QStringLiteral("PaneCode") + number;
    }, "opening a regex hit lost its UTF-16 source position");
    host.capture(evidence.filePath("files-browser-regex.png"));

    field<QCheckBox>(panel, "loomAiMarkdownFormatted")->click();
    auto* formatted = field<QTextBrowser>(panel, "loomAiMarkdownPreview");
    until([&] { return formatted->isVisible() && !preview.isVisible() && formatted->toPlainText().contains(number); },
          "Markdown did not switch to its rendered preview");
    verify(!formatted->openExternalLinks() && formatted->document()->firstBlock().blockFormat().headingLevel() == 1,
           "Markdown did not render the heading inside the local preview");
    field<QCheckBox>(panel, "loomAiMarkdownFormatted")->click();
    expectText(panel, "# Files Panel Proof");

    select(panel, "swatch.png");
    expectMedia(panel, red);
    select(panel, "pages.pdf");
    expectMedia(panel, green);
    field<QPushButton>(panel, "loomAiMediaNext")->click();
    expectMedia(panel, blue);
    verify(field<QLabel>(panel, "loomAiMediaPage")->text() == QStringLiteral("第 2 / 2 页"), "PDF page changed without a matching page label");
    host.capture(evidence.filePath("files-browser-pdf.png"));
}

void useApprovedMaterial(InstalledHost& host, const QDir& trial)
{
    control<QPushButton>(host, "loomAiNew")->click();
    until([&] { return !control<QListWidget>(host, "loomAiSessions")->currentItem(); }, "the new draft still targeted the old conversation");
    auto& panel = openPanel(host, filesDll);
    select(panel, "north");
    select(panel, "approved.md");
    expectText(panel, number);
    auto* attach = field<QPushButton>(panel, "loomAiAttachWorkspaceFile");
    until([&] { return attach->isEnabled(); }, "the verified text file could not be attached");
    attach->click();
    auto* material = control<QLabel>(host, "loomAiMaterial");
    auto* send = control<QPushButton>(host, "loomAiSend");
    auto* consent = control<QCheckBox>(host, "loomAiAllowMaterialUpload");
    control<QPlainTextEdit>(host, "loomAiPrompt")->setPlainText(
        QStringLiteral("Read the attached file and reply with only its numeric Files panel verification code."));
    verify(material->isVisible() && material->text() == approved && consent->isVisible() && !consent->isChecked() &&
           !send->isEnabled() && consent->text().contains(qEnvironmentVariable("LOOM_AI_VLLM_ENDPOINT")),
           "attaching a path did not require explicit model-bound approval");
    consent->click();
    until([&] { return send->isEnabled(); }, "confirming the attached material did not enable send");
    QFile marker(trial.filePath("send-approved"));
    verify(marker.open(QIODevice::WriteOnly | QIODevice::NewOnly) && marker.write("1") == 1,
           "could not record explicit material approval");
    marker.close();
    send->click();
    until([&] { return answersWith(host, number) == 1 && control<QPushButton>(host, "loomAiStop")->isHidden(); },
          "local vLLM did not answer using the approved file", 65000);
    verify(!material->isVisible() && !consent->isVisible(), "the completed attachment remained authorized for a future turn");
}

void selectWorkspace(InstalledHost& host)
{
    until([&] { return control<QComboBox>(host, "loomAiWorkspace")->findText(workspace) >= 0; }, "the persisted workspace was missing");
    selectInstalledWorkspace(host, workspace);
}

void expectHistory(InstalledHost& host, int expectedSessions)
{
    auto* sessions = control<QListWidget>(host, "loomAiSessions");
    until([&] { return sessions->count() == expectedSessions; }, "Files changed the number of persisted workspace conversations");
    const auto seeded = sessions->findItems(historyMarker, Qt::MatchContains);
    verify(seeded.size() == 1, "the original conversation no longer has its stored title");
    sessions->setCurrentItem(seeded.first());
    until([&] { return answersWith(host, historyMarker) == 1; }, "the pre-upgrade conversation did not reopen");
}

void noProvider(InstalledHost& host, const QPointer<QWidget>& oldPanel)
{
    until([&] { return oldPanel.isNull() && !host.published<WorkspaceBrowserPort>(workspaceBrowserKey) &&
        !host.published<WorkspaceFilesPort>(workspaceFilesKey) && !host.published<WorkspaceSearchPort>(workspaceSearchKey) &&
        !host.published<WorkspaceQueryPort>(workspaceQueryKey) && !host.published<WorkspaceMediaPort>(workspaceMediaKey) &&
        !host.published<WorkspaceReviewPort>(workspaceReviewKey); }, "retiring Files left its widget or services active");
    if (auto* fallback = visiblePanel(host)) {
        verify(moduleOf(*fallback) == llmDll && !field<QPushButton>(*fallback, "loomAiAttachWorkspaceFile")->isEnabled(),
               "the fallback reused an attachment from a retired provider");
    }
    verify(host.chat() && !control<QComboBox>(host, "loomAiMode")->isEnabled(), "retiring Files impaired standalone LLM chat");
}

void exercise(const QStringList& args)
{
    const QDir trial(args[4]);
    const QDir evidence(args[5]);
    const auto phase = args[6];
    const auto history = trial.filePath("history");
    std::cout << "Starting Files browser phase " << phase.toStdString() << std::endl;
    if (phase != "rollback") {
        verify(QDir().mkpath(history), "could not create isolated history");
        QSettings model(QDir(history).filePath("models.ini"), QSettings::IniFormat);
        model.setValue("provider", phase == "seed" ? "replay" : "vllm");
        model.setValue("endpoint", qEnvironmentVariable("LOOM_AI_VLLM_ENDPOINT"));
        model.setValue("model", qEnvironmentVariable("LOOM_AI_VLLM_MODEL", "qwen35-4b"));
        model.sync();
        verify(model.status() == QSettings::NoError, "could not configure isolated model settings");
    }
    InstalledHost host(args[0], trial.filePath("workspace"));
    if (phase == "seed") {
        host.install(args[1], llm);
        host.configureHistory(history);
        host.showChat();
        createInstalledWorkspace(host, workspace);
        noProvider(host, {});
        host.install(args[2], files);
        verify(host.installed(llm).version == "0.14.0" && host.installed(files).version == "0.5.0", "wrong package revision for upgrade seed");
        verify(!host.published<WorkspaceBrowserPort>(workspaceBrowserKey), "legacy Files published a contributed widget");
        auto& fallback = openPanel(host, llmDll);
        const QDir records(trial.filePath("records"));
        makeMedia(records);
        chooseInstalledWorkspaceRoot(host, records.path());
        select(fallback, "north");
        select(fallback, "approved.md");
        expectText(fallback, number);
        submit(host, historyMarker);
        until([&] { return answersWith(host, historyMarker) == 1 && control<QPushButton>(host, "loomAiStop")->isHidden(); },
              "could not seed the pre-upgrade conversation through standalone LLM");
        host.capture(evidence.filePath("files-browser-legacy.png"));
        const auto previous = host.installed(files).packageHash;
        const auto updated = host.install(args[3], files);
        verify(updated != previous && host.installed(files).pending && host.installed(files).version == "0.6.0",
               "Files replacement did not stage for process restart");
    } else {
        host.showChat();
        selectWorkspace(host);
        expectHistory(host, phase == "rollback" ? 2 : 1);
        const bool upgraded = phase == "upgrade";
        if (!upgraded) {
            noProvider(host, {});
            host.install(args[2], files);
        }
        const auto installed = host.installed(files);
        verify(!installed.pending && installed.version == (upgraded ? "0.6.0" : "0.5.0"),
               "restart did not activate the expected Files package");
        std::cout << files.toStdString() << ' ' << installed.version.toStdString() << ' ' << installed.packageHash.toStdString() << std::endl;
        if (upgraded) until([&] { return host.published<WorkspaceBrowserPort>(workspaceBrowserKey); }, "Files did not publish the browser contribution");
        else verify(!host.published<WorkspaceBrowserPort>(workspaceBrowserKey), "rollback retained the Files browser contribution");
        auto& panel = openPanel(host, upgraded ? filesDll : llmDll);
        if (!upgraded) {
            select(panel, "north");
            select(panel, "approved.md");
            expectText(panel, number);
            auto* sessions = control<QListWidget>(host, "loomAiSessions");
            const auto approvedHistory = sessions->findItems("Read the attached file", Qt::MatchStartsWith);
            verify(approvedHistory.size() == 1, "the Files 0.6 conversation no longer has its stored title");
            sessions->setCurrentItem(approvedHistory.first());
            until([&] { return answersWith(host, number) == 1; }, "rollback lost the answer committed with Files 0.6");
            host.capture(evidence.filePath("files-browser-rollback.png"));
        } else {
            verifyBrowser(host, panel, evidence);
            useApprovedMaterial(host, trial);
            QPointer<QWidget> stoppedPanel(&panel);
            select(panel, "pages.pdf");
            host.setEnabled(files, false);
            noProvider(host, stoppedPanel);
            host.setEnabled(files, true);
            until([&] { return host.published<WorkspaceBrowserPort>(workspaceBrowserKey); }, "re-enabling Files did not republish its browser");
            auto& restarted = openPanel(host, filesDll);
            verify(field<QPlainTextEdit>(restarted, "loomAiFilePreview")->toPlainText().isEmpty(), "the new widget reused a dead provider's preview");
            QPointer<QWidget> removedPanel(&restarted);
            host.remove(files);
            noProvider(host, removedPanel);
            host.capture(evidence.filePath("files-browser-uninstalled.png"));
        }
    }
    for (const auto& notification : host.notificationTexts()) std::cout << notification.toStdString() << '\n';
    host.close();
    std::cout << phase.toStdString() << " workspace browser passed" << std::endl;
}
}

int main(int argc, char** argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("LoomAiIntegration"));
    QStandardPaths::setTestModeEnabled(true);
    try {
        const auto args = app.arguments().mid(1);
        verify(args.size() == 7 && QStringList{"seed", "upgrade", "rollback"}.contains(args[6]),
               "expected runtime, LLM, previous Files, current Files, trial, evidence and phase");
        const auto profile = QFileInfo(args[4]).fileName();
        verify(profile.startsWith("loom-files-pane-"), "expected an isolated Files installation trial");
        QCoreApplication::setApplicationName(profile);
        exercise(args);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
