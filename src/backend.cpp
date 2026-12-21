#include "backend.h"

#include <QColor>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QUrl>
#include <QtConcurrent>
#include <algorithm>
#include <utility>

#include "pdfstore.h"

const QList<double> &Backend::penWidths() {
    static const QList<double> w{1.5, 2.5, 5.0};
    return w;
}

const QList<double> &Backend::highlightWidths() {
    static const QList<double> w{14, 22, 32};
    return w;
}

Backend::Backend(FilePicker *picker, QObject *parent)
    : QObject(parent), m_picker(picker), m_settings("omanote", "omanote") {
    // Colors and widths persist; the tool always starts as the pen.
    m_penColor = m_settings.value("penColor", m_penColor).toString();
    m_penSize = std::clamp(m_settings.value("penSize", 1).toInt(), 0, 2);
    m_highlightColor = m_settings.value("highlightColor", m_highlightColor).toString();
    m_highlightSize = std::clamp(m_settings.value("highlightSize", 1).toInt(), 0, 2);

    connect(m_picker, &FilePicker::opened, this, [this](const QString &path) {
        m_picking = false;
        load(path);
    });
    connect(m_picker, &FilePicker::saved, this, [this](const QString &path, bool replaces) {
        m_picking = false;
        updateBusy();
        if (!m_doc || m_doc != m_saveAsDoc) {
            cancelAwaitingSave(); // Asked for a document that's closed now.
            return;
        }
        m_awaitingSave = false;
        if (replaces)
            askOverwrite(path, false);
        else
            saveTo(path);
    });
    connect(m_picker, &FilePicker::cancelled, this, [this] {
        m_picking = false;
        updateBusy();
        cancelAwaitingSave();
    });
    connect(m_picker, &FilePicker::failed, this, [this](const QString &message) {
        m_picking = false;
        updateBusy();
        cancelAwaitingSave();
        reportError(message);
    });
}

QString Backend::title() const {
    if (!m_doc)
        return {};
    return m_doc->filePath().isEmpty() ? tr("Untitled Note") : QFileInfo(m_doc->filePath()).fileName();
}

void Backend::setDocument(Document *doc) {
    if (m_doc)
        m_doc->deleteLater();
    m_doc = doc;
    if (doc)
        doc->setParent(this);
    emit documentChanged();
    emit titleChanged();
}

void Backend::setError(const QString &message) {
    if (message == m_error)
        return;
    m_error = message;
    emit errorChanged();
}

void Backend::reportError(const QString &message) {
    // Errors surface in the window: inline on the start screen, as a status
    // line over an open document.
    if (m_doc)
        emit status(message);
    else
        setError(message);
}

void Backend::cancelAwaitingSave() {
    if (m_awaitingSave) {
        m_awaitingSave = false;
        emit saveCancelled();
    }
}

void Backend::updateBusy() {
    if (busy() != m_wasBusy) {
        m_wasBusy = busy();
        emit busyChanged();
    }
}

void Backend::newNote() {
    cancelLoad();
    setError({});
    setDocument(Document::createNote());
}

void Backend::openDialog() {
    rememberDocument();
    m_picking = true;
    updateBusy();
    m_picker->openPdf();
}

void Backend::openFile(const QString &pathOrUrl) {
    rememberDocument();
    const QUrl url(pathOrUrl);
    load(url.isLocalFile() ? url.toLocalFile() : pathOrUrl);
}

void Backend::rememberDocument() {
    m_replacing = m_doc;
    m_replacingVersion = m_doc ? m_doc->version() : 0;
}

// Parsing runs on a worker so a big PDF never freezes the window; the
// result is applied only if nothing newer was asked for meanwhile.
void Backend::load(const QString &path) {
    const int ticket = ++m_openTicket;
    m_loading = true;
    updateBusy();
    struct Result { bool ok; PdfStore::Loaded loaded; QString error; };
    auto *watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, path, ticket] {
        watcher->deleteLater();
        if (ticket != m_openTicket)
            return;
        m_loading = false;
        updateBusy();
        const Result r = watcher->result();
        if (!r.ok) {
            reportError(r.error);
            return;
        }
        // The window stays usable while the dialog is up and the file loads.
        const bool agreed = m_doc == m_replacing && (!m_doc || m_doc->version() == m_replacingVersion);
        if (m_doc && m_doc->dirty() && !agreed) {
            m_opened = Opened{path, r.loaded};
            emit replaceAsked();
            return;
        }
        show(path, r.loaded);
    });
    watcher->setFuture(QtConcurrent::run([path] {
        Result r;
        r.ok = PdfStore::load(path, r.loaded, r.error);
        return r;
    }));
}

void Backend::cancelLoad() {
    ++m_openTicket;
    m_loading = false;
    updateBusy();
}

void Backend::show(const QString &path, const PdfStore::Loaded &loaded) {
    setError({});
    setDocument(Document::fromLoaded(path, loaded));
    if (loaded.keptInk)
        emit status(tr("Some earlier ink can't be edited anymore and is now part of the page"));
}

void Backend::acceptOpen() {
    if (const auto opened = std::exchange(m_opened, std::nullopt))
        show(opened->path, opened->loaded);
}

void Backend::cancelOpen() { m_opened.reset(); }

void Backend::save() {
    if (!m_doc)
        return;
    if (m_saving && m_running.doc == m_doc) {
        saveTo(m_running.path); // Queues behind the running save, same file.
        return;
    }
    if (m_doc->needsSaveAs()) {
        saveAs();
        return;
    }
    const QString path = m_doc->filePath();
    // Nothing new to write: leave the file, and its date, alone.
    if (!m_doc->dirty() && QFileInfo::exists(path)) {
        emit status(tr("No changes to save"));
        emit saved();
        return;
    }
    if (m_doc->changedOnDisk())
        askOverwrite(path, true);
    else
        saveTo(path);
}

void Backend::saveAs() {
    if (!m_doc)
        return;
    m_awaitingSave = true;
    m_saveAsDoc = m_doc;
    m_picking = true;
    updateBusy();
    QString suggestion = m_doc->filePath();
    if (!suggestion.isEmpty() && m_doc->isExternal() && !m_doc->fromOmanote()) {
        // Never suggest overwriting someone else's original.
        const QFileInfo info(suggestion);
        suggestion = info.absolutePath() + "/" + info.completeBaseName() + tr(" (notes)") + ".pdf";
    }
    m_picker->savePdf(suggestion);
}

void Backend::askOverwrite(const QString &path, bool changed) {
    m_unconfirmed = Save{m_doc, path};
    emit overwriteAsked(QFileInfo(path).fileName(), changed);
}

void Backend::acceptOverwrite() {
    const auto save = std::exchange(m_unconfirmed, std::nullopt);
    if (save && save->doc && save->doc == m_doc)
        saveTo(save->path);
}

void Backend::cancelOverwrite() {
    if (std::exchange(m_unconfirmed, std::nullopt))
        emit saveCancelled();
}

// The PDF is built and written on a worker from a snapshot, so saving a
// big notebook never stalls the pen; ink added meanwhile stays unsaved.
bool Backend::saveTo(const QString &path) {
    if (!m_doc)
        return false;
    if (m_saving) {
        // Asked again mid-save (say, Save in the close prompt after more
        // ink): run once the current one is done, and only then report
        // saved, so nothing acts on a file that misses the newest ink. The
        // running save may also belong to a document closed since.
        m_queued = Save{m_doc, path};
        return true;
    }
    m_saving = true;
    m_running = Save{m_doc, path};
    updateBusy();
    const SaveJob job = m_doc->prepareSave();
    struct Result { bool ok; QString error; FileStamp written; };
    auto *watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, job] {
        watcher->deleteLater();
        m_saving = false;
        const Save done = std::exchange(m_running, Save{});
        const auto queued = std::exchange(m_queued, std::nullopt);
        const Result r = watcher->result();
        if (r.ok && done.doc) {
            done.doc->finishSave(job, done.path, r.written);
            emit titleChanged();
        }
        const bool current = done.doc && done.doc == m_doc;
        const bool follows = queued && queued->doc && queued->doc == m_doc;
        // A failed save would only fail again, unless the next one differs.
        if (follows && (!current || queued->path != done.path || (r.ok && m_doc->dirty()))) {
            if (!r.ok)
                reportError(r.error);
            saveTo(queued->path); // saved() comes when this one finishes.
            return;
        }
        updateBusy();
        if (r.ok)
            emit status(tr("Saved %1").arg(QFileInfo(done.path).fileName()));
        else
            reportError(r.error);
        // Whatever waits on a save waits for the open document's.
        if (!current)
            return;
        if (r.ok)
            emit saved();
        else
            emit saveCancelled();
    });
    watcher->setFuture(QtConcurrent::run([job, path] {
        Result r;
        r.ok = Document::writeJob(job, path, &r.error, &r.written);
        return r;
    }));
    return true;
}

void Backend::closeDocument() {
    cancelLoad();
    setDocument(nullptr);
}

void Backend::store() {
    m_settings.setValue("penColor", m_penColor);
    m_settings.setValue("penSize", m_penSize);
    m_settings.setValue("highlightColor", m_highlightColor);
    m_settings.setValue("highlightSize", m_highlightSize);
}

void Backend::setTool(int tool) {
    tool = std::clamp(tool, 0, 2);
    if (tool == m_tool) return;
    m_tool = tool;
    emit toolChanged();
}

void Backend::setPenColor(const QString &color) {
    if (color == m_penColor || !QColor::isValidColorName(color)) return;
    m_penColor = color;
    store();
    emit toolChanged();
}

void Backend::setPenSize(int size) {
    size = std::clamp(size, 0, 2);
    if (size == m_penSize) return;
    m_penSize = size;
    store();
    emit toolChanged();
}

void Backend::setHighlightColor(const QString &color) {
    if (color == m_highlightColor || !QColor::isValidColorName(color)) return;
    m_highlightColor = color;
    store();
    emit toolChanged();
}

void Backend::setHighlightSize(int size) {
    size = std::clamp(size, 0, 2);
    if (size == m_highlightSize) return;
    m_highlightSize = size;
    store();
    emit toolChanged();
}

double Backend::penWidth() const { return penWidths()[m_penSize]; }
double Backend::highlightWidth() const { return highlightWidths()[m_highlightSize]; }
