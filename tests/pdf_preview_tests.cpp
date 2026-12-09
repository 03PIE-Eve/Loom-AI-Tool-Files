#include "pdf_preview.hpp"
#include <loom_ai/workspace_media.hpp>
#include <QCoreApplication>
#include <QDebug>
#include <QImage>
#include <future>
#include <stdexcept>

namespace {
using Code = plugin_runtime::ErrorCode;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
QByteArray num(int n) { return QByteArray::number(n); }

QByteArray document(int pages, bool protectedPage = false)
{
    QVector<QByteArray> objects{"<< /Type /Catalog /Pages 2 0 R >>", {}};
    QByteArray kids;
    for (int i = 0; i < pages; ++i) {
        const int page = objects.size() + 1;
        kids += num(page) + " 0 R ";
        const auto size = i == 0 ? "240 120" : "1500 3000";
        const auto content = protectedPage ? QByteArray{} : " /Contents " + num(page + 1) + " 0 R";
        objects.append(QByteArray("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ") + size + "] /Resources <<>>" + content + " >>");
        if (!protectedPage) {
            const auto draw = QByteArray(i == 0 ? "1 0 0 rg " : "0 0 1 rg ") + "0 0 " + size + " re f\n";
            objects.append("<< /Length " + num(draw.size()) + " >>\nstream\n" + draw + "endstream");
        }
    }
    objects[1] = "<< /Type /Pages /Kids [" + kids + "] /Count " + num(pages) + " >>";
    QByteArray encrypt;
    if (protectedPage) {
        // Standard PDF revision 2. Fixed test owner/user passwords are
        // "owner" and "preview". The empty page has no encrypted streams.
        encrypt = " /Encrypt " + num(objects.size() + 1) + " 0 R /ID [<4c6f6f6d466978747572655064663031> <4c6f6f6d466978747572655064663031>]";
        objects.append("<< /Filter /Standard /V 1 /R 2 /P -4 "
            "/O <91e9094058bc1301b5792f083fb7902b1665671bdd8bd89ee01076c248489ffe> "
            "/U <63d4c5bd4ce11d37119c2c58122fba4c93b36bbdb7c6d8dd6358620cf0682977> >>");
    }
    QByteArray pdf("%PDF-1.4\n");
    QByteArray offsets("0000000000 65535 f \n");
    for (int i = 0; i < objects.size(); ++i) {
        offsets += num(pdf.size()).rightJustified(10, '0') + " 00000 n \n";
        pdf += num(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const auto xref = pdf.size();
    return pdf + "xref\n0 " + num(objects.size() + 1) + "\n" + offsets +
        "trailer\n<< /Size " + num(objects.size() + 1) + " /Root 1 0 R" + encrypt + " >>\nstartxref\n" + num(xref) + "\n%%EOF\n";
}

void reject(const QByteArray& bytes, int page, Code expected, const files::Cancelled& cancel = [] { return false; })
{
    try { (void)files::renderPdf(bytes, page, cancel); }
    catch (const plugin_runtime::ErrorInfo& error) { CHECK(error.code == expected); return; }
    throw std::runtime_error("Unexpectedly rendered a rejected document");
}
void verify()
{
    const auto source = document(2);
    auto never = [] { return false; };
    for (int index = 0; index < 2; ++index) {
        const auto page = files::renderPdf(source, index, never);
        CHECK(page.pageCount == 2 && page.png.size() <= loom_ai::ports::maxWorkspaceMediaPngBytes);
        const auto image = QImage::fromData(page.png, "PNG");
        CHECK(!image.isNull() && image.width() <= 1600 && image.height() <= 1600);
        const auto center = image.pixelColor(image.width() / 2, image.height() / 2);
        if (index == 0) {
            CHECK(image.width() == 2 * image.height() && center.red() > 245 && center.blue() < 10);
        } else {
            CHECK(image.height() == 1600 && image.width() == 800 && center.blue() > 245 && center.red() < 10);
        }
    }
    reject(source, -1, Code::InvalidArgument);
    reject(source, 2, Code::InvalidArgument);
    CHECK(files::renderPdf(document(1000), 999, never).pageCount == 1000);
    reject(document(1001), 0, Code::StepLimitExceeded);
    reject(QByteArray(16 * 1024 * 1024 + 1, 'x'), 0, Code::StepLimitExceeded);
    reject("not a PDF", 0, Code::InvalidArgument);
    reject(document(1, true), 0, Code::InvalidArgument);
    reject(source, 0, Code::OperationCancelled, []{ return true; });
    int checks = 0;
    reject(source, 1, Code::OperationCancelled, [&]{ return ++checks >= 3; });
    CHECK(files::renderPdf(source, 0, never).pageCount == 2);
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { std::async(std::launch::async, verify).get(); }
    catch (const plugin_runtime::ErrorInfo& error) { qCritical() << QString::fromStdString(error.message); return 1; }
    catch (const std::exception& error) { qCritical() << error.what(); return 1; }
    return 0;
}
