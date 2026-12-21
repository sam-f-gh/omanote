#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPdfWriter>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QtTest>
#include <poppler-qt6.h>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>

#include "backend.h"
#include "document.h"
#include "filepicker.h"
#include "ink.h"
#include "noteview.h"
#include "pdfstore.h"
#include "portalfilepicker.h"
#include "theme.h"
#include "tilerenderer.h"
#include "translator.h"
#include "viewport.h"

namespace {
StrokePtr line(QPointF a, QPointF b, Tool tool = Tool::Pen, float pressure = 0.5f) {
    auto s = std::make_shared<Stroke>();
    s->id = Document::newId();
    s->tool = tool;
    s->width = tool == Tool::Highlighter ? 14 : 2.5f;
    for (int i = 0; i <= 20; ++i) {
        const QPointF p = a + (b - a) * (i / 20.0);
        s->samples.append({float(p.x()), float(p.y()), pressure + 0.02f * (i % 5)});
    }
    return s;
}

// A two-page "foreign" PDF with real text, the second page left blank.
QString externalPdf(const QString &dir) {
    const QString path = dir + "/external.pdf";
    QPdfWriter writer(path);
    writer.setPageSize(QPageSize(QPageSize::A4));
    writer.setResolution(72);
    writer.setCreator("tests");
    QPainter p(&writer);
    QFont font("Sans");
    font.setPixelSize(24);
    p.setFont(font);
    p.drawText(QPointF(72, 100), "Hello original text");
    p.drawRect(QRectF(72, 200, 200, 100));
    writer.newPage();
    p.end();
    return path;
}

QString pageText(const QString &path, int page) {
    auto doc = Poppler::Document::load(path);
    if (!doc || page >= doc->numPages())
        return {};
    return doc->page(page)->text(QRectF());
}

int popplerPages(const QString &path) {
    auto doc = Poppler::Document::load(path);
    return doc ? doc->numPages() : -1;
}

QColor pixel(const QString &path, int page, QPointF pt) {
    auto doc = Poppler::Document::load(path);
    const QImage img = doc->page(page)->renderToImage(72, 72);
    return img.pixelColor(pt.toPoint());
}

void write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(contents);
}
}

// Answers Save As with a fixed path; tests never open real dialogs.
class FakePicker : public FilePicker {
public:
    QString path;
    bool waits = false; // Leaves the dialog "open"; the test answers.
    void openPdf() override { if (!waits) emit cancelled(); }
    void savePdf(const QString &) override { if (!waits) emit saved(path); }
};

// Three pages with a line each, at y = 300, 400 and 500, saved by Omanote.
QString annotatedPdf(const QString &dir) {
    const QString src = dir + "/three.pdf", out = dir + "/annotated.pdf";
    {
        QPdfWriter writer(src);
        writer.setPageSize(QPageSize(QPageSize::A4));
        writer.setResolution(72);
        QPainter p(&writer);
        for (int i = 0; i < 3; ++i) {
            if (i) writer.newPage();
            p.drawText(QPointF(72, 100), QString("Page %1").arg(i + 1));
        }
    }
    QString error;
    std::unique_ptr<Document> doc(Document::open(src, &error));
    for (int i = 0; i < 3; ++i)
        doc->addStroke(doc->page(i), line({72, 300.0 + i * 100}, {400, 300.0 + i * 100}));
    return doc->save(out, &error) ? out : QString();
}

// Rewrites a PDF the way another program would: `keep` pages in that order,
// with `edit` applied to the whole file.
void rewrite(const QString &from, const QString &to, const QList<int> &keep,
             const std::function<void(QPDF &)> &edit = {}) {
    const QByteArray in = from.toLocal8Bit(), out = to.toLocal8Bit();
    QPDF q;
    q.processFile(in.constData());
    QPDFPageDocumentHelper helper(q);
    auto pages = helper.getAllPages();
    for (auto &page : pages)
        helper.removePage(page);
    for (int i : keep)
        helper.addPage(pages[size_t(i)], false);
    if (edit)
        edit(q);
    QPDFWriter w(q, out.constData());
    w.write();
}

// Files from before 0.1.4: ink forms carry no key to their stroke data.
void dropKeys(QPDF &q) {
    for (auto &page : QPDFPageDocumentHelper(q).getAllPages()) {
        auto xobjects = page.getObjectHandle().getKey("/Resources").getKey("/XObject");
        for (const auto &key : xobjects.getKeys())
            if (xobjects.getKey(key).getDict().hasKey("/Omanote"))
                xobjects.getKey(key).getDict().replaceKey("/Omanote", QPDFObjectHandle::newBool(true));
    }
}

bool inkAt(const QString &path, int page, double y) { return pixel(path, page, {200, y}).value() < 120; }

class OmanoteTests : public QObject {
    Q_OBJECT

private slots:
    // --- Ink -------------------------------------------------------------
    void pressureModulatesWidth() {
        QCOMPARE(Ink::radiusFor(Tool::Pen, 2.5f, 0.5f), 1.25f);
        QVERIFY(Ink::radiusFor(Tool::Pen, 2.5f, 1.0f) > Ink::radiusFor(Tool::Pen, 2.5f, 0.2f));
        QCOMPARE(Ink::radiusFor(Tool::Highlighter, 14, 0.1f), 7.f);
    }

    void outlineCoversStrokeWithoutHoles() {
        auto s = line({10, 10}, {100, 60});
        const QPainterPath path = *s->path();
        QVERIFY(path.contains(QPointF(55, 35)));
        QVERIFY(!path.contains(QPointF(55, 50)));
        // A sharp hairpin must still fill solid (no winding cancellation).
        Stroke v;
        for (int i = 0; i <= 40; ++i)
            v.samples.append({float(i < 20 ? i * 2.5 : (40 - i) * 2.5), float(i < 20 ? i * 2.5 : 50 + (i - 20) * 0.05), .5f});
        for (int i = 0; i < v.samples.size(); ++i)
            QVERIFY(v.path()->contains(v.point(i)));
    }

    void pressureSwellStaysInOutline() {
        // Samples so close that each circle swallows its neighbour's: the
        // swell at the middle has no capsule body and must still be drawn.
        Stroke s;
        s.width = 5.0f;
        s.samples = {{0, 0, 0.2f}, {0.5f, 0, 0.9f}, {1.0f, 0, 0.2f}, {20.0f, 0, 0.2f}};
        const float r = s.radius(1);
        QVERIFY(r > 3);
        QVERIFY(s.path()->contains(QPointF(0.5, r * 0.9)));
        QVERIFY(s.path()->contains(QPointF(0.5, -r * 0.9)));
    }

    void eraserHitsWholeStroke() {
        auto s = line({10, 10}, {100, 10});
        QVERIFY(Ink::hits(*s, {50, 0}, {50, 20}));
        QVERIFY(Ink::hits(*s, {50, 16}, {50, 16})); // 5 pt eraser + 1.25 half width
        QVERIFY(!Ink::hits(*s, {50, 20}, {60, 20}));
    }

    void simplifyKeepsShape() {
        auto s = line({0, 0}, {100, 0});
        for (auto &p : s->samples) p.p = 0.5f;
        const auto simple = Ink::simplify(s->samples, Tool::Pen, 2.5f);
        QCOMPARE(simple.size(), 2);
    }

    void straightStrokesStayLight() {
        // A simplified straight line is two samples far apart: two end caps
        // and one body (31 path elements), not a dozen spline steps (86).
        Stroke s;
        s.samples = {{0, 0, .5f}, {300, 0, .5f}};
        const QPainterPath path = Ink::outline(s);
        QVERIFY2(path.elementCount() <= 31, qPrintable(QString::number(path.elementCount())));
        QVERIFY(path.contains(QPointF(150, 1)));
        QVERIFY(!path.contains(QPointF(150, 2)));
        QVERIFY(Ink::hits(s, {150, 6}, {150, 6}));
        QVERIFY(!Ink::hits(s, {150, 7}, {150, 7}));
    }

    void curvedStrokesFollowTheSpline() {
        // Sparse samples on a circle: the outline must hug the Catmull-Rom
        // curve through them, just inside its edge, all the way round.
        Stroke s;
        for (int i = 0; i <= 12; ++i) {
            const double a = i * M_PI / 12;
            s.samples.append({float(100 + 80 * std::cos(a)), float(100 + 80 * std::sin(a)), .5f});
        }
        const QPainterPath path = Ink::outline(s);
        auto spline = [&](int i, double t) {
            const int n = s.samples.size();
            const QPointF p0 = s.point(std::max(0, i - 1)), p1 = s.point(i), p2 = s.point(i + 1),
                          p3 = s.point(std::min(n - 1, i + 2));
            const double t2 = t * t, t3 = t2 * t;
            return 0.5 * ((2 * p1) + (-p0 + p2) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t2 +
                          (-p0 + 3 * p1 - 3 * p2 + p3) * t3);
        };
        const double r = s.radius(0), inset = 0.06;
        for (int i = 0; i + 1 < s.samples.size(); ++i)
            for (int k = 1; k < 20; ++k) {
                const double t = k / 20.0;
                const QPointF p = spline(i, t), d = spline(i, t + 1e-4) - spline(i, t - 1e-4);
                const QPointF normal = QPointF(-d.y(), d.x()) / std::hypot(d.x(), d.y());
                QVERIFY(path.contains(p + normal * (r - inset)));
                QVERIFY(path.contains(p - normal * (r - inset)));
                QVERIFY(!path.contains(p + normal * (r + inset)));
            }
    }

    void strokeJsonRoundTrip() {
        auto s = line({1.234, 5.678}, {50, 60}, Tool::Highlighter, 0.7f);
        s->color = QColor("#ffd60a");
        auto back = Ink::fromJson(Ink::toJson(*s));
        QVERIFY(back);
        QCOMPARE(back->id, s->id);
        QCOMPARE(back->tool, Tool::Highlighter);
        QCOMPARE(back->color, s->color);
        QCOMPARE(back->samples.size(), s->samples.size());
        QCOMPARE(back->samples[0].x, 1.23f);
        QVERIFY(qAbs(back->samples[3].p - s->samples[3].p) < 0.001f);
    }

    // --- Document & history ---------------------------------------------
    void newNoteKeepsTrailingBlank() {
        std::unique_ptr<Document> doc(Document::createNote());
        QCOMPARE(doc->pageCount(), 1);
        QVERIFY(doc->needsSaveAs()); // Only a never-saved note asks where.
        doc->addStroke(doc->page(0), line({10, 10}, {50, 50}));
        QCOMPARE(doc->pageCount(), 2);
        QVERIFY(!doc->page(1)->hasInk());
        QVERIFY(doc->dirty());
    }

    void undoRedoTracksDirty() {
        std::unique_ptr<Document> doc(Document::createNote());
        auto page = doc->page(0);
        auto s = line({10, 10}, {50, 50});
        doc->addStroke(page, s);
        doc->beginErase();
        doc->eraseLive(page, s);
        doc->endErase();
        QVERIFY(page->strokes.isEmpty());
        doc->undo();
        QCOMPARE(page->strokes.size(), 1);
        doc->undo();
        QVERIFY(!doc->dirty());
        QVERIFY(!doc->canUndo());
        doc->redo();
        QCOMPARE(page->strokes.size(), 1);
        QVERIFY(doc->clearPage(page));
        QVERIFY(page->strokes.isEmpty());
        doc->undo();
        QCOMPARE(page->strokes.size(), 1);
        const int before = doc->pageCount();
        doc->insertPage(1);
        QCOMPARE(doc->pageCount(), before + 1);
        doc->undo();
        QCOMPARE(doc->pageCount(), before);
    }

    void undoRedoReachableFromQml() {
        // The toolbar and Ctrl+Z call these from QML.
        const QMetaObject *mo = &Document::staticMetaObject;
        QVERIFY(mo->indexOfMethod("undo()") >= 0);
        QVERIFY(mo->indexOfMethod("redo()") >= 0);
        std::unique_ptr<Document> doc(Document::createNote());
        doc->addStroke(doc->page(0), line({10, 10}, {50, 50}));
        QVERIFY(QMetaObject::invokeMethod(doc.get(), "undo"));
        QVERIFY(doc->page(0)->strokes.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(doc.get(), "redo"));
        QCOMPARE(doc->page(0)->strokes.size(), 1);
    }

    void appendPaperStaysOutOfHistory() {
        std::unique_ptr<Document> doc(Document::createNote());
        doc->appendPaper();
        QCOMPARE(doc->pageCount(), 2);
        QVERIFY(!doc->dirty());
        QVERIFY(!doc->canUndo());
        QCOMPARE(doc->saveRange(), std::make_pair(0, 0)); // Trimmed on save.
    }

    void unusedPaperIsTrimmedFromTheEnd() {
        std::unique_ptr<Document> doc(Document::createNote());
        for (int i = 0; i < 4; ++i)
            doc->appendPaper();
        doc->addStroke(doc->page(2), line({10, 10}, {50, 50})); // Ink on sheet 3.
        // Sheets 4..5 (plus the trailing one) are blank paper at the end.
        QVERIFY(doc->trimPaperAfter(0));
        QCOMPARE(doc->pageCount(), 3);       // Stops at the inked sheet.
        QVERIFY(doc->page(2)->hasInk());
        QVERIFY(!doc->trimPaperAfter(0));    // Blank sheets before ink stay.
        std::unique_ptr<Document> fresh(Document::createNote());
        fresh->appendPaper();
        QVERIFY(fresh->trimPaperAfter(0));
        QCOMPARE(fresh->pageCount(), 1);     // Never below one page.
        QVERIFY(!fresh->trimPaperAfter(0));
    }

    // --- Trimming ---------------------------------------------------------
    void trimsLeadingAndTrailingBlanks() {
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        while (doc->pageCount() < 6)
            doc->insertPage(doc->pageCount());
        doc->addStroke(doc->page(2), line({10, 10}, {50, 50}));
        doc->addStroke(doc->page(4), line({10, 10}, {50, 50}));
        // Pages: blank blank ink blank ink blank (+ no auto page: 5 is blank).
        QCOMPARE(doc->saveRange(), std::make_pair(2, 4));
        const QString path = dir.path() + "/trim.pdf";
        QString error;
        QVERIFY2(doc->save(path, &error), qPrintable(error));
        QCOMPARE(popplerPages(path), 3);
        // Memory follows the file: leading blanks gone, view stays consistent.
        QVERIFY(doc->page(0)->hasInk());
        QVERIFY(!doc->page(1)->hasInk());
        QVERIFY(doc->page(2)->hasInk());
        QVERIFY(!doc->dirty());
    }

    void emptyNoteSavesOneBlankPage() {
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        doc->insertPage(1);
        QString error;
        QVERIFY(doc->save(dir.path() + "/empty.pdf", &error));
        QCOMPARE(popplerPages(dir.path() + "/empty.pdf"), 1);
    }

    void externalKeepsOriginalBlankPages() {
        QTemporaryDir dir;
        const QString src = externalPdf(dir.path());
        QString error;
        std::unique_ptr<Document> doc(Document::open(src, &error));
        QVERIFY2(doc, qPrintable(error));
        QCOMPARE(doc->pageCount(), 2);
        QVERIFY(!doc->needsSaveAs()); // An existing file saves in place.
        doc->addStroke(doc->page(0), line({72, 120}, {300, 120}));
        doc->insertPage(2); // blank note page at the end, trimmed on save
        QVERIFY(doc->save(dir.path() + "/out.pdf", &error));
        QCOMPARE(popplerPages(dir.path() + "/out.pdf"), 2);
    }

    // --- Round trip ------------------------------------------------------
    void roundTripRestoresAndErasesWithoutGhosts() {
        QTemporaryDir dir;
        const QString src = externalPdf(dir.path());
        const QString out = dir.path() + "/annotated.pdf";
        QString error;
        std::unique_ptr<Document> doc(Document::open(src, &error));
        auto keep = line({72, 400}, {400, 400}, Tool::Pen, 0.8f);
        auto gone = line({72, 500}, {400, 500});
        auto mark = line({72, 92}, {300, 92}, Tool::Highlighter);
        mark->color = QColor("#ffd60a");
        doc->addStroke(doc->page(0), keep);
        doc->addStroke(doc->page(0), gone);
        doc->addStroke(doc->page(0), mark);
        QVERIFY(doc->save(out, &error));

        // Ink shows in a standard viewer, original text still selectable.
        QVERIFY(pageText(out, 0).contains("Hello original text"));
        QVERIFY(pixel(out, 0, {200, 500}).value() < 80);
        const QColor hl = pixel(out, 0, {250, 90});
        QVERIFY2(hl.blue() < 190 && hl.red() > 240, qPrintable(hl.name()));

        std::unique_ptr<Document> again(Document::open(out, &error));
        QVERIFY2(again, qPrintable(error));
        QVERIFY(again->fromOmanote());
        QVERIFY(!again->needsSaveAs());
        QCOMPARE(again->pageCount(), 2);
        auto strokes = again->page(0)->strokes;
        QCOMPARE(strokes.size(), 3);
        QCOMPARE(strokes[0]->id, keep->id);
        QCOMPARE(strokes[0]->samples.size(), keep->samples.size());
        QVERIFY(qAbs(strokes[0]->samples[5].p - keep->samples[5].p) < 0.001f);
        QCOMPARE(strokes[2]->tool, Tool::Highlighter);

        // Opening rewrites nothing: the old ink is hidden through its layer.
        QFile saved(out);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(again->source()->readAll(), saved.readAll());
        auto raw = Poppler::Document::load(again->source()->path());
        QVERIFY(raw->page(0)->renderToImage(72, 72).pixelColor(200, 500).value() < 80);
        TileRenderer::hideInk(*raw);
        QVERIFY(raw->page(0)->renderToImage(72, 72).pixelColor(200, 500).value() > 240);
        QVERIFY(pageText(out, 0).contains("Hello original text"));

        again->beginErase();
        again->eraseLive(again->page(0), strokes[1]);
        again->endErase();
        QVERIFY(again->save(out, &error));
        QVERIFY(pixel(out, 0, {200, 500}).value() > 240); // no ghost
        QVERIFY(pixel(out, 0, {200, 400}).value() < 80);

        std::unique_ptr<Document> third(Document::open(out, &error));
        QCOMPARE(third->page(0)->strokes.size(), 2);
        QVERIFY(pageText(out, 0).contains("Hello original text"));
        QFile f(out);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray bytes = f.readAll();
        const QJsonObject meta = QJsonDocument::fromJson(PdfStore::metadata(bytes)).object();
        QCOMPARE(meta.value("version").toInt(), 2);
        QCOMPARE(meta.value("pages").toArray()[0].toObject().value("strokes").toArray().size(), 2);
        // Saving the same document repeatedly must not grow it (no stacked overlays).
        QVERIFY(third->save(dir.path() + "/again.pdf", &error));
        QVERIFY(QFileInfo(dir.path() + "/again.pdf").size() < bytes.size() + 512);
    }

    void noteRoundTripKeepsInfinitePaper() {
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        doc->addStroke(doc->page(0), line({50, 50}, {200, 80}));
        QString error;
        const QString path = dir.path() + "/note.pdf";
        QVERIFY(doc->save(path, &error));
        QCOMPARE(popplerPages(path), 1);
        std::unique_ptr<Document> again(Document::open(path, &error));
        QVERIFY(again);
        QVERIFY(!again->isExternal());
        QCOMPARE(again->pageCount(), 2); // ink on page 1, fresh paper below
        QVERIFY(again->page(0)->note);
    }

    void rotatedPageInkLandsWhereDrawn() {
        QTemporaryDir dir;
        // A landscape page made by rotating portrait A4 by 90°.
        std::unique_ptr<Document> base(Document::createNote());
        QString error;
        const QString plain = dir.path() + "/plain.pdf";
        QVERIFY(base->save(plain, &error));
        {
            QPDF q;
            q.processFile(plain.toLocal8Bit().constData());
            QPDFPageDocumentHelper(q).getAllPages()[0].getObjectHandle().replaceKey("/Rotate", QPDFObjectHandle::newInteger(90));
            const QByteArray name = (dir.path() + "/rot.pdf").toLocal8Bit(); // Must outlive the writer.
            QPDFWriter w(q, name.constData());
            w.write();
        }
        std::unique_ptr<Document> doc(Document::open(dir.path() + "/rot.pdf", &error));
        QVERIFY2(doc, qPrintable(error));
        QVERIFY(doc->page(0)->size.width() > doc->page(0)->size.height());
        doc->addStroke(doc->page(0), line({100, 100}, {300, 100}));
        QVERIFY(doc->save(dir.path() + "/rot-out.pdf", &error));
        QVERIFY(pixel(dir.path() + "/rot-out.pdf", 0, {200, 100}).value() < 80);
        QVERIFY(pixel(dir.path() + "/rot-out.pdf", 0, {200, 300}).value() > 240);
    }

    void reportsUnreadableFiles() {
        QTemporaryDir dir;
        write(dir.path() + "/bad.pdf", "not a pdf");
        QString error;
        QVERIFY(!Document::open(dir.path() + "/bad.pdf", &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!Document::open(dir.path() + "/missing.pdf", &error));
    }

    void samplesCodecRoundTrips() {
        QVector<Sample> in{{0, 0, 0.5f}, {12.34f, -5.67f, 1.f}, {595.28f, 842.f, 0.f}, {595.27f, 841.99f, 0.333f}};
        const QString data = Ink::encodeSamples(in);
        const auto out = Ink::decodeSamples(data);
        QCOMPARE(out.size(), in.size());
        for (int i = 0; i < in.size(); ++i) {
            QVERIFY(qAbs(out[i].x - in[i].x) < 0.006f);
            QVERIFY(qAbs(out[i].y - in[i].y) < 0.006f);
            QVERIFY(qAbs(out[i].p - in[i].p) < 0.0006f);
        }
        // Real strokes move in small steps: ~5 bytes a sample before base64.
        QVector<Sample> dense;
        for (int i = 0; i < 200; ++i)
            dense.append({float(100 + i * 0.7), float(200 + 5 * std::sin(i * 0.2)), float(0.5 + 0.1 * std::sin(i * 0.1))});
        QVERIFY(Ink::encodeSamples(dense).size() < dense.size() * 7); // v1 JSON: ~20
        // Format 1 still loads.
        auto v1 = Ink::fromJson(QJsonObject{{"id", "7"}, {"tool", "pen"}, {"color", "#000000"}, {"width", 2.5},
                                            {"points", QJsonArray{1, 2, 0.5, 3, 4, 0.6}}});
        QVERIFY(v1);
        QCOMPARE(v1->samples.size(), 2);
    }

    void boundsCoverOutline() {
        auto s = line({10, 10}, {200, 120}, Tool::Pen, 1.0f);
        const QRectF fromPath = s->path()->boundingRect();
        s->finalize();
        QVERIFY(s->bounds().contains(fromPath));
        s->releasePath();
        QVERIFY(s->path()); // Rebuilt on demand.
    }

    void undoneInkKeepsItsPaper() {
        // Ink on sheet 2, undone, then the reader scrolls back up: the blank
        // sheet must stay so redo has somewhere to put the stroke back.
        std::unique_ptr<Document> doc(Document::createNote());
        doc->addStroke(doc->page(0), line({10, 10}, {50, 50}));
        const PagePtr second = doc->page(1);
        doc->addStroke(second, line({10, 10}, {50, 50}));
        doc->undo();
        doc->trimPaperAfter(0);
        QCOMPARE(doc->indexOf(second), 1);
        doc->redo();
        QVERIFY(doc->page(1)->hasInk());
        QCOMPARE(doc->pageCount(), 3); // And fresh paper below it again.
    }

    void historyIsBounded() {
        std::unique_ptr<Document> doc(Document::createNote());
        for (int i = 0; i < Document::MaxHistory + 20; ++i)
            doc->addStroke(doc->page(0), line({10, 10 + i * 0.1}, {50, 50}));
        int undos = 0;
        while (doc->canUndo()) { doc->undo(); ++undos; }
        QCOMPARE(undos, Document::MaxHistory);
        QVERIFY(doc->dirty()); // The oldest strokes can't be undone, so it's still changed.
    }

    void saveJobKeepsNewInkDirty() {
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        doc->addStroke(doc->page(0), line({10, 10}, {50, 50}));
        const SaveJob job = doc->prepareSave();
        doc->addStroke(doc->page(0), line({60, 60}, {90, 90})); // Drawn while saving.
        QString error;
        QVERIFY(Document::writeJob(job, dir.path() + "/a.pdf", &error));
        doc->finishSave(job, dir.path() + "/a.pdf", FileStamp::of(dir.path() + "/a.pdf"));
        QVERIFY(doc->dirty());
        QVERIFY(!doc->needsSaveAs());
        std::unique_ptr<Document> back(Document::open(dir.path() + "/a.pdf", &error));
        QCOMPARE(back->page(0)->strokes.size(), 1);
    }

    void saveThatTrimsLeadingBlanksKeepsNewInkDirty() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.pdf";
        std::unique_ptr<Document> doc(Document::createNote());
        doc->insertPage(1);
        doc->addStroke(doc->page(1), line({10, 10}, {50, 50})); // Sheet 1 stays blank.
        const SaveJob job = doc->prepareSave();
        QCOMPARE(job.leadingBlanks.size(), 1);
        doc->addStroke(doc->page(1), line({60, 60}, {90, 90})); // Drawn while saving.
        QVERIFY(Document::writeJob(job, path, nullptr));
        doc->finishSave(job, path, FileStamp::of(path));
        QCOMPARE(doc->pageCount(), 2); // The leading blank is gone...
        QVERIFY(doc->dirty());         // ...but the new stroke isn't in the file.
    }

    void saveKeepsDirtyWhenHistoryLandsOnTheSameIndex() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.pdf";
        // Full history: a new step drops the oldest, so the index stays put.
        std::unique_ptr<Document> full(Document::createNote());
        for (int i = 0; i < Document::MaxHistory + 1; ++i)
            full->addStroke(full->page(0), line({10, 10 + i * 0.1}, {50, 50}));
        SaveJob job = full->prepareSave();
        full->addStroke(full->page(0), line({60, 60}, {90, 90}));
        QVERIFY(Document::writeJob(job, path, nullptr));
        full->finishSave(job, path, FileStamp::of(path));
        QVERIFY(full->dirty());
        // Undo then a different stroke: same index, different ink.
        std::unique_ptr<Document> doc(Document::createNote());
        doc->addStroke(doc->page(0), line({10, 10}, {50, 50}));
        job = doc->prepareSave();
        doc->undo();
        doc->addStroke(doc->page(0), line({60, 60}, {90, 90}));
        QVERIFY(Document::writeJob(job, path, nullptr));
        doc->finishSave(job, path, FileStamp::of(path));
        QVERIFY(doc->dirty());
        // Nothing done meanwhile: clean.
        job = doc->prepareSave();
        QVERIFY(Document::writeJob(job, path, nullptr));
        doc->finishSave(job, path, FileStamp::of(path));
        QVERIFY(!doc->dirty());
    }

    void saveAskedForMidSaveRunsBeforeSaved() {
        // Save in the close prompt while a save runs: the prompt's follow-up
        // (closing, quitting) must wait for a file with the newest ink.
        QTemporaryDir dir;
        FakePicker picker;
        picker.path = dir.path() + "/a.pdf";
        Backend backend(&picker);
        backend.newNote();
        Document *doc = backend.document();
        doc->addStroke(doc->page(0), line({10, 10}, {50, 50}));
        QSignalSpy saved(&backend, &Backend::saved);
        backend.save(); // Untitled: Save As, answered at once.
        QVERIFY(backend.busy());
        doc->addStroke(doc->page(0), line({60, 60}, {90, 90}));
        backend.save();
        QTRY_COMPARE(saved.size(), 1);
        QVERIFY(!backend.busy());
        QVERIFY(!doc->dirty());
        QString error;
        std::unique_ptr<Document> back(Document::open(picker.path, &error));
        QVERIFY2(back, qPrintable(error));
        QCOMPARE(back->page(0)->strokes.size(), 2);
        QTest::qWait(50);
        QCOMPARE(saved.size(), 1);
    }

    // --- Files other programs touched --------------------------------------
    void inkFollowsPagesMovedElsewhere_data() {
        QTest::addColumn<bool>("keyed");
        QTest::newRow("keyed") << true;
        QTest::newRow("before 0.1.4") << false;
    }
    void inkFollowsPagesMovedElsewhere() {
        QFETCH(bool, keyed);
        QTemporaryDir dir;
        const QString in = annotatedPdf(dir.path()), out = dir.path() + "/moved.pdf";
        // Page 2 deleted, the others swapped.
        rewrite(in, out, {2, 0}, keyed ? std::function<void(QPDF &)>() : dropKeys);
        PdfStore::Loaded loaded;
        QString error;
        QVERIFY2(PdfStore::load(out, loaded, error), qPrintable(error));
        QVERIFY(!loaded.keptInk);
        QCOMPARE(loaded.pages.size(), 2);
        QCOMPARE(loaded.pages[0].strokes.size(), 1);
        QCOMPARE(loaded.pages[1].strokes.size(), 1);
        QVERIFY(qAbs(loaded.pages[0].strokes[0]->samples[0].y - 500) < 0.1);
        QVERIFY(qAbs(loaded.pages[1].strokes[0]->samples[0].y - 300) < 0.1);
        // Saved again: ink still there, and the deleted page's strokes gone.
        QVERIFY(PdfStore::save(loaded.source, loaded.pages, loaded.origin, out, error));
        QVERIFY(inkAt(out, 0, 500));
        QVERIFY(inkAt(out, 1, 300));
        QFile f(out);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(PdfStore::metadata(f.readAll())).object().value("pages").toArray().size(), 2);
    }

    void untouchedOldFilesStayEditable() {
        QTemporaryDir dir;
        const QString in = annotatedPdf(dir.path()), out = dir.path() + "/old.pdf";
        rewrite(in, out, {0, 1, 2}, dropKeys);
        PdfStore::Loaded loaded;
        QString error;
        QVERIFY(PdfStore::load(out, loaded, error));
        QVERIFY(!loaded.keptInk);
        for (const auto &page : loaded.pages)
            QCOMPARE(page.strokes.size(), 1);
    }

    // Ink whose strokes are lost must stay visible, and survive later saves.
    void inkWithoutStrokesBecomesContent_data() {
        QTest::addColumn<bool>("newerFormat");
        QTest::newRow("merged into another PDF") << false;
        QTest::newRow("newer format") << true;
    }
    void inkWithoutStrokesBecomesContent() {
        QFETCH(bool, newerFormat);
        QTemporaryDir dir;
        const QString in = annotatedPdf(dir.path()), out = dir.path() + "/foreign.pdf";
        rewrite(in, out, {0, 1, 2}, [&](QPDF &q) {
            auto root = q.getRoot();
            if (newerFormat) {
                root.getKey("/PieceInfo").getKey("/Omanote")
                    .replaceKey("/Private", q.newStream(R"({"format":"omanote","version":99,"pages":[]})"));
            } else {
                root.removeKey("/PieceInfo");
                root.removeKey("/OCProperties");
            }
        });
        QString error;
        // Two rounds: new ink on top must replace neither the old ink nor,
        // on the second save, itself.
        for (int round = 1; round <= 2; ++round) {
            PdfStore::Loaded loaded;
            QVERIFY2(PdfStore::load(out, loaded, error), qPrintable(error));
            QCOMPARE(loaded.keptInk, round == 1);
            QCOMPARE(loaded.pages[0].strokes.size(), round - 1);
            auto shown = Poppler::Document::load(loaded.source->path());
            TileRenderer::hideInk(*shown);
            QVERIFY(shown->page(0)->renderToImage(72, 72).pixelColor(200, 300).value() < 120);
            loaded.pages[0].strokes.append(line({72, 600.0 + round * 50}, {400, 600.0 + round * 50}));
            QVERIFY(PdfStore::save(loaded.source, loaded.pages, loaded.origin, out, error));
            for (int i = 0; i < 3; ++i)
                QVERIFY(inkAt(out, i, 300 + i * 100));
            QVERIFY(inkAt(out, 0, 650));
            QCOMPARE(inkAt(out, 0, 700), round == 2);
        }
    }

    void missingTemporaryFolderFailsTheOpen() {
        QTemporaryDir dir;
        const QString in = annotatedPdf(dir.path()), out = dir.path() + "/broken.pdf";
        rewrite(in, out, {0, 1, 2}, [](QPDF &q) { q.getRoot().getKey("/OCProperties").getKey("/D").removeKey("/Order"); });
        const QByteArray old = qgetenv("TMPDIR");
        const auto restore = qScopeGuard([&] { old.isNull() ? qunsetenv("TMPDIR") : qputenv("TMPDIR", old); });
        PdfStore::Loaded loaded;
        QString error;
        qputenv("TMPDIR", "/nonexistent");
        QVERIFY(!PdfStore::load(out, loaded, error)); // Never as blank pages.
        QVERIFY(!error.isEmpty());
    }

    void oversizedStrokeDataIsRefused() {
        QTemporaryDir dir;
        const QString in = annotatedPdf(dir.path()), out = dir.path() + "/bomb.pdf";
        rewrite(in, out, {0, 1, 2}, [](QPDF &q) {
            q.getRoot().getKey("/PieceInfo").getKey("/Omanote")
                .replaceKey("/Private", q.newStream(std::string(300 << 20, ' ')));
        });
        QVERIFY(QFileInfo(out).size() < 2 << 20);
        PdfStore::Loaded loaded;
        QString error;
        QVERIFY(PdfStore::load(out, loaded, error));
        QVERIFY(loaded.keptInk);
    }

    void pagesGoneFromTheOriginalAreNotBlanked() {
        QTemporaryDir dir;
        const QString path = annotatedPdf(dir.path()), shorter = dir.path() + "/short.pdf";
        rewrite(path, shorter, {0});
        QString error;
        std::unique_ptr<Document> doc(Document::open(dir.path() + "/three.pdf", &error));
        doc->addStroke(doc->page(2), line({72, 700}, {400, 700}));
        QFile from(shorter), to(dir.path() + "/three.pdf");
        QVERIFY(from.open(QIODevice::ReadOnly) && to.open(QIODevice::WriteOnly | QIODevice::Truncate));
        to.write(from.readAll());
        to.close();
        QVERIFY(doc->changedOnDisk());
        const QString out = dir.path() + "/out.pdf";
        QVERIFY2(doc->save(out, &error), qPrintable(error));
        QCOMPARE(popplerPages(out), 2); // The page left, and one for the ink.
        QVERIFY(inkAt(out, 1, 700));
    }

    // --- Saving and opening ------------------------------------------------
    void saveWithoutChangesWritesNothing() {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        const QString path = externalPdf(dir.path());
        backend.openFile(path);
        QTRY_VERIFY(backend.hasDocument());
        auto bytes = [&] { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        const QByteArray original = bytes();
        QSignalSpy saved(&backend, &Backend::saved);
        backend.save();
        QCOMPARE(saved.size(), 1); // Whatever waits on the save goes ahead.
        QVERIFY(!backend.busy());
        QCOMPARE(bytes(), original);

        Document *doc = backend.document();
        doc->addStroke(doc->page(0), line({10, 10}, {90, 90}));
        backend.save();
        QTRY_COMPARE(saved.size(), 2);
        const QByteArray once = bytes();
        QVERIFY(once != original);
        backend.save();
        QCOMPARE(saved.size(), 3);
        QVERIFY(!backend.busy());
        QCOMPARE(bytes(), once);

        doc->undo(); // Differs from the file again.
        backend.save();
        QVERIFY(backend.busy());
        QTRY_COMPARE(saved.size(), 4);
        // A deleted file is written again even without changes.
        QVERIFY(QFile::remove(path));
        backend.save();
        QTRY_COMPARE(saved.size(), 5);
        QVERIFY(QFile::exists(path));
    }

    void saveAsksBeforeOverwritingOtherChanges() {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        const QString path = externalPdf(dir.path());
        backend.openFile(path);
        QTRY_VERIFY(backend.hasDocument());
        QFile f(path);
        QVERIFY(f.open(QIODevice::Append));
        f.write("\n% someone else\n");
        f.close();
        const qint64 size = QFileInfo(path).size();
        backend.document()->addStroke(backend.document()->page(0), line({10, 10}, {90, 90}));
        QSignalSpy asked(&backend, &Backend::overwriteAsked), saved(&backend, &Backend::saved),
            cancelled(&backend, &Backend::saveCancelled);
        backend.save();
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked[0][1].toBool(), true);
        backend.cancelOverwrite();
        QCOMPARE(cancelled.size(), 1);
        QCOMPARE(QFileInfo(path).size(), size);
        backend.save();
        backend.acceptOverwrite();
        QTRY_COMPARE(saved.size(), 1);
        // Our own save is not someone else's change.
        backend.document()->addStroke(backend.document()->page(0), line({10, 90}, {90, 10}));
        backend.save();
        QTRY_COMPARE(saved.size(), 2);
        QCOMPARE(asked.size(), 2);
    }

    void saveAsAsksWhenTheExtensionMeetsAFile() {
        QTemporaryDir dir;
        const QString path = externalPdf(dir.path()), typed = dir.path() + "/external";
        QCOMPARE(PortalFilePicker::saveTarget(typed), std::make_pair(path, true));
        QCOMPARE(PortalFilePicker::saveTarget(path), std::make_pair(path, false)); // The dialog asked.
        QCOMPARE(PortalFilePicker::saveTarget(dir.path() + "/new"), std::make_pair(dir.path() + "/new.pdf", false));

        FakePicker picker;
        picker.waits = true;
        Backend backend(&picker);
        backend.newNote();
        QSignalSpy asked(&backend, &Backend::overwriteAsked), saved(&backend, &Backend::saved);
        backend.saveAs();
        emit picker.saved(path, true);
        QCOMPARE(asked.size(), 1);
        QVERIFY(!backend.busy());
        backend.acceptOverwrite();
        QTRY_COMPARE(saved.size(), 1);
    }

    void openingAsksAboutInkAddedMeanwhile() {
        QTemporaryDir dir;
        FakePicker picker;
        picker.waits = true;
        const QString path = externalPdf(dir.path());
        Backend backend(&picker);
        backend.newNote();
        QPointer<Document> note = backend.document();
        note->addStroke(note->page(0), line({10, 10}, {90, 90}));
        QSignalSpy asked(&backend, &Backend::replaceAsked);

        backend.openDialog(); // The user agreed to discard what's there so far,
        note->addStroke(note->page(0), line({10, 90}, {90, 10})); // but not this.
        emit picker.opened(path);
        QTRY_COMPARE(asked.size(), 1);
        QCOMPARE(backend.document(), note.data());
        backend.cancelOpen();
        backend.acceptOpen(); // Nothing left to accept.
        QCOMPARE(backend.document(), note.data());

        backend.openDialog();
        emit picker.opened(path);
        QTRY_COMPARE(backend.title(), QString("external.pdf"));
        QCOMPARE(asked.size(), 1);
    }

    void newNoteDropsARunningLoad() {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        backend.openFile(externalPdf(dir.path()));
        backend.newNote();
        QVERIFY(!backend.busy());
        QTest::qWait(300);
        QCOMPARE(backend.title(), QString("Untitled Note"));
    }

    void saveBehindAnotherDocumentsSave() {
        // A closes while still saving; B's save must write B, and only then
        // report saved.
        QTemporaryDir dir;
        FakePicker picker;
        picker.path = dir.path() + "/b.pdf";
        Backend backend(&picker);
        backend.openFile(externalPdf(dir.path()));
        QTRY_VERIFY(backend.hasDocument());
        backend.document()->addStroke(backend.document()->page(0), line({10, 10}, {90, 90}));
        QSignalSpy saved(&backend, &Backend::saved);
        backend.save();
        backend.newNote();
        Document *b = backend.document();
        b->addStroke(b->page(0), line({10, 10}, {90, 90}));
        backend.save();
        QTRY_COMPARE(saved.size(), 1);
        QVERIFY(QFile::exists(picker.path));
        QVERIFY(!b->dirty());
        QVERIFY(!backend.busy());
    }

    // --- Gestures ----------------------------------------------------------
    void interruptedEraseCanBeUndone() {
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        auto stroke = line({10, 10}, {90, 90});
        doc->addStroke(doc->page(0), stroke);
        QString error;
        QVERIFY(doc->save(dir.path() + "/a.pdf", &error));
        QSignalSpy history(doc.get(), &Document::historyChanged);
        doc->beginErase();
        doc->eraseLive(doc->page(0), stroke);
        QVERIFY(doc->dirty()); // Already, not only once the pen lifts.
        QCOMPARE(history.size(), 1);
        doc->beginErase(); // The first gesture never ended.
        doc->endErase();
        QVERIFY(doc->dirty());
        doc->undo();
        QCOMPARE(doc->page(0)->strokes.size(), 1);
        QVERIFY(!doc->dirty());
    }

    void savingKeepsThePageBeingWrittenOn() {
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        doc->insertPage(1);
        doc->addStroke(doc->page(1), line({10, 10}, {90, 90}));
        const PagePtr first = doc->page(0);
        doc->setWritingOn(first);
        QString error;
        QVERIFY(doc->save(dir.path() + "/a.pdf", &error));
        QVERIFY(doc->indexOf(first) == 0);
        doc->setWritingOn(nullptr);
        doc->addStroke(first, line({10, 10}, {90, 90}));
        QVERIFY(doc->dirty());
    }

    void mouseStrokesSurviveOtherInput() {
        QQuickWindow window;
        window.resize(900, 900);
        std::unique_ptr<Document> doc(Document::createNote());
        NoteView view(window.contentItem());
        view.setSize({900, 900});
        view.setDocument(doc.get());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        view.addPage();
        const PagePtr added = doc->page(1);
        QTest::mousePress(&window, Qt::LeftButton, {}, {400, 300});
        QTest::mouseMove(&window, {430, 310});
        doc->undo(); // Would take away the page under the pen.
        QTest::mousePress(&window, Qt::MiddleButton, {}, {430, 310});
        QTest::mouseRelease(&window, Qt::MiddleButton, {}, {430, 310});
        QCOMPARE(added->strokes.size(), 0); // Still drawing.
        QTest::mouseMove(&window, {460, 330});
        QTest::mouseRelease(&window, Qt::LeftButton, {}, {460, 330});
        QCOMPARE(added->strokes.size(), 1);
        QVERIFY(doc->indexOf(added) >= 0);
        doc->undo();
        QCOMPARE(added->strokes.size(), 0);
        doc->undo();
        QCOMPARE(doc->indexOf(added), -1);
    }

    void savingDoesNotPinOutlines() {
        // Saving builds every stroke's outline; off-screen ones mustn't stay
        // in memory afterwards.
        QTemporaryDir dir;
        std::unique_ptr<Document> doc(Document::createNote());
        auto s = line({10, 10}, {200, 80});
        doc->addStroke(doc->page(0), s);
        s->releasePath();
        QString error;
        QVERIFY(doc->save(dir.path() + "/a.pdf", &error));
        QVERIFY(!s->hasCachedPath());
        std::unique_ptr<Document> back(Document::open(dir.path() + "/a.pdf", &error));
        QCOMPARE(back->page(0)->strokes.size(), 1);
    }

    void tileGridCoversPage() {
        const QSizeF page(595.28, 842);
        const double scale = 1.7;
        const QSize grid = TileRenderer::gridSize(page, scale);
        qint64 area = 0;
        for (int y = 0; y < grid.height(); ++y)
            for (int x = 0; x < grid.width(); ++x)
                area += qint64(TileRenderer::tilePixels(page, scale, x, y).width()) *
                        TileRenderer::tilePixels(page, scale, x, y).height();
        QCOMPARE(area, qint64(std::ceil(page.width() * scale)) * qint64(std::ceil(page.height() * scale)));
    }

    void rendererDrawsTilesOffThread() {
        TileRenderer renderer(2);
        QSignalSpy spy(&renderer, &TileRenderer::rendered);
        auto s = line({10, 10}, {200, 10}, Tool::Pen, 1.0f);
        s->finalize();
        renderer.setJobs({TileRenderer::Job{1, -1, {595.28, 842}, 1.0, 0, 0, 3, {s}},
                          TileRenderer::Job{1, -1, {595.28, 842}, 1.0, 1, 1, 3, {s}}});
        QTRY_COMPARE(spy.size(), 2);
        for (const auto &args : spy) {
            const QImage img = args.at(5).value<QImage>();
            const int tx = args.at(2).toInt();
            QCOMPARE(img.size(), TileRenderer::tilePixels({595.28, 842}, 1.0, tx, args.at(3).toInt()).size());
            if (tx == 0)
                QVERIFY(img.pixelColor(100, 10).value() < 80);
        }
    }

    void rendererReleasesCachesWhenIdle() {
        QTemporaryDir dir;
        QString error;
        const SourcePtr source = PdfSource::open(externalPdf(dir.path()), error);
        QVERIFY(source);
        TileRenderer renderer(2);
        renderer.setPdf(source);
        QSignalSpy spy(&renderer, &TileRenderer::rendered);
        const TileRenderer::Job job{1, 0, {595.28, 842}, 1.0, 0, 0, 1, {}};
        renderer.setJobs({job});
        QTRY_COMPARE(spy.size(), 1);
        QVERIFY(renderer.cachedBytes() > 0);
        renderer.releaseIdle();
        QCOMPARE(renderer.cachedBytes(), 0);
        // Cold again: the worker reopens the PDF and renders the same pixels.
        renderer.setJobs({TileRenderer::Job{1, 0, {595.28, 842}, 1.0, 0, 0, 2, {}}});
        QTRY_COMPARE(spy.size(), 2);
        QCOMPARE(spy[1].at(5).value<QImage>(), spy[0].at(5).value<QImage>());
    }

    void rendererSkipsPlainWhiteTiles() {
        QTemporaryDir dir;
        QString error;
        const SourcePtr source = PdfSource::open(externalPdf(dir.path()), error);
        QVERIFY(source);
        TileRenderer renderer(2);
        renderer.setPdf(source);
        QSignalSpy spy(&renderer, &TileRenderer::rendered);
        // The second page is blank: no pixels are worth a texture or a cache.
        renderer.setJobs({TileRenderer::Job{2, 1, {595.28, 842}, 1.0, 0, 0, 1, {}}});
        QTRY_COMPARE(spy.size(), 1);
        QVERIFY(spy[0].at(5).value<QImage>().isNull());
        QCOMPARE(renderer.cachedBytes(), 0);
        // Ink on that white paper still gets a real tile.
        auto s = line({10, 10}, {200, 10}, Tool::Pen, 1.0f);
        s->finalize();
        renderer.setJobs({TileRenderer::Job{2, 1, {595.28, 842}, 1.0, 0, 0, 2, {s}}});
        QTRY_COMPARE(spy.size(), 2);
        const QImage inked = spy[1].at(5).value<QImage>();
        QVERIFY(!inked.isNull());
        QVERIFY(inked.pixelColor(100, 10).value() < 80);
        QVERIFY(inked.pixelColor(100, 100).value() > 240);
        // A tile with PDF content is kept as before.
        renderer.setJobs({TileRenderer::Job{1, 0, {595.28, 842}, 1.0, 0, 0, 1, {}}});
        QTRY_COMPARE(spy.size(), 3);
        QVERIFY(!spy[2].at(5).value<QImage>().isNull());
        QVERIFY(renderer.cachedBytes() > 0);
    }

    void popupsBuildTheirContentOnlyWhenOpened() {
        // The help overlay and the color grid start empty, fill in on open,
        // and load without a single QML warning.
        QTemporaryDir dir;
        Theme theme(dir.path());
        QQmlEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &list) {
            for (const auto &e : list) warnings << e.toString();
        });
        engine.rootContext()->setContextProperty("theme", &theme);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport QtQuick.Controls\n"
                          "ApplicationWindow { width: 800; height: 600; visible: true\n"
                          "  HelpOverlay { objectName: 'help' }\n  ColorGrid { objectName: 'grid' } }",
                          QUrl::fromLocalFile(QStringLiteral(SRCDIR "/")));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        for (const char *name : {"help", "grid"}) {
            QObject *popup = root->findChild<QObject *>(name);
            QVERIFY(popup);
            auto *loader = popup->property("contentItem").value<QQuickItem *>();
            QVERIFY(loader);
            QVERIFY(!loader->property("item").value<QObject *>());
            QMetaObject::invokeMethod(popup, "open");
            QTRY_VERIFY(loader->property("item").value<QObject *>());
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(popup->property("width").toDouble() > 200);
            QVERIFY(popup->property("height").toDouble() > 100);
            QMetaObject::invokeMethod(popup, "close");
            QTRY_VERIFY(!popup->property("visible").toBool());
        }
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
    }

    // --- Viewport ----------------------------------------------------------
    void viewportLocksAndRecenters() {
        Viewport v;
        v.setViewSize({1000, 800});
        v.setPages({{595, 842}, {595, 842}});
        v.zoomAt(1.0, {500, 400});
        v.panBy(200, 0);
        QCOMPARE(v.panX(), 0.0);
        v.zoomAt(3.0, {800, 400});
        QVERIFY(!v.horizontallyLocked());
        QVERIFY(v.panX() != 0);
        QVERIFY(qAbs(v.panX()) <= v.maxPanX());
        v.panBy(10000, 0);
        QCOMPARE(v.panX(), v.maxPanX());
        v.zoomAt(2.0, {500, 400});
        QCOMPARE(v.panX(), v.maxPanX()); // clamped inward as it shrinks
        v.zoomAt(1.0, {900, 400});
        QCOMPARE(v.panX(), 0.0);
        v.panBy(0, 100000);
        // A whole first page of room above page one: its top can reach
        // the bottom of the view and beyond.
        QCOMPARE(v.scrollY(), -842 * v.zoom());
        QVERIFY(v.toScreen(v.pageDocRect(0).topLeft()).y() > 800);
        v.panBy(0, -100000);
        QCOMPARE(v.scrollY(), v.maxScrollY());
        QCOMPARE(v.zoom(), 1.0);
        v.zoomAt(100, {0, 0});
        QCOMPARE(v.zoom(), Viewport::MaxZoom);
    }

    void viewportMapsPages() {
        Viewport v;
        v.setViewSize({1000, 800});
        v.setPages({{595, 842}, {595, 842}});
        v.zoomAt(1.0, {0, 0});
        QPointF local;
        QCOMPARE(v.pageAt(v.toScreen({0, 100}), &local), 0);
        QVERIFY(qAbs(local.x() - 297.5) < 1e-6);
        QCOMPARE(v.pageAt(v.toScreen({0, 842 + Viewport::Gap / 2})), -1);
        QCOMPARE(v.pageAt(v.toScreen({0, 900})), 1);
        QCOMPARE(v.pageAt(v.toScreen({-400, 100})), -1);
    }

    // --- Theme & i18n ------------------------------------------------------
    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QString("#FFD60A"));
        QVERIFY(theme.dark());
    }

    void themeFollowsColorsLive() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.path() + "/theme/colors.toml",
              "accent = \"#112233\"\nbackground = \"#1a1b26\"\nforeground = \"#c0caf5\"\nmode = \"dark\"\n");
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QString("#112233"));
        QCOMPARE(theme.accentForeground(), QString("white"));
        QVERIFY(theme.dark());
        write(dir.path() + "/theme/colors.toml",
              "accent = \"#005C32\"\nbackground = \"#DEDBC8\"\nforeground = \"#0c0c14\"\nmode = \"light\"\n");
        QTRY_VERIFY(!theme.dark());
        QCOMPARE(theme.background(), QString("#DEDBC8"));
        QVERIFY(Theme::luminance(theme.backdrop()) < Theme::luminance("#ffffff"));
    }

    void themeFollowsHyprlandRounding() {
        QTemporaryDir dir;
        const QString response = dir.filePath("response.json"), command = dir.filePath("hyprctl");
        write(command, "#!/bin/sh\ncat '" + response.toUtf8() + "'\n");
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        write(response, "{\"int\":0}");
        Theme theme(dir.path(), nullptr, command);
        QCOMPARE(theme.radius(), 0);
        write(response, "{\"int\":6}");
        QTRY_COMPARE(theme.radius(), 6);
    }

    void translatorFallsBack() {
        QTemporaryDir dir;
        write(dir.path() + "/language", "pt-BR\n");
        write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open PDF": "Abrir PDF"})");
        write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open PDF"), QString("Abrir PDF"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorPlurals() {
        QTemporaryDir dir;
        write(dir.path() + "/language", "ru\n");
        write(dir.path() + "/ru.json", R"({"%n pages": {"one": "%n страница", "few": "%n страницы", "many": "%n страниц"}})");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n pages", nullptr, 21), QString("%n страница"));
        QCOMPARE(translator.translate("Main", "%n pages", nullptr, 3), QString("%n страницы"));
        QCOMPARE(translator.translate("Main", "%n pages", nullptr, 5), QString("%n страниц"));
    }

    void shippedCatalogsAreValid() {
        QDir dir(QStringLiteral(SRCDIR) + "/i18n");
        const auto files = dir.entryList({"*.json"});
        QVERIFY(files.contains("da.json"));
        for (const auto &name : files) {
            QFile f(dir.filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QJsonParseError err;
            QJsonDocument::fromJson(f.readAll(), &err);
            QVERIFY2(err.error == QJsonParseError::NoError, qPrintable(name + ": " + err.errorString()));
        }
    }
};

QTEST_MAIN(OmanoteTests)
#include "omanote_tests.moc"
