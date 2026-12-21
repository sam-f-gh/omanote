#pragma once

#include <QVariantMap>

#include "filepicker.h"

// Open and Save As through org.freedesktop.portal.FileChooser, so dialogs
// match the desktop and respect sandboxing. Pattern from Omacut (MIT).
class PortalFilePicker : public FilePicker {
    Q_OBJECT

public:
    explicit PortalFilePicker(QObject *parent = nullptr);

    void openPdf() override;
    void savePdf(const QString &suggestedPath) override;
    // The path to save to for a name typed in the dialog, and whether that
    // replaces a file the dialog, which saw only the typed name, didn't ask about.
    static std::pair<QString, bool> saveTarget(const QString &typed);

private slots:
    void handleResponse(uint response, const QVariantMap &results);

private:
    enum class Action { None, Open, Save };
    void request(const QString &method, const QString &title, QVariantMap options, Action action);
    void subscribeResponse(bool on);

    QString m_requestPath;
    Action m_action = Action::None;
};
