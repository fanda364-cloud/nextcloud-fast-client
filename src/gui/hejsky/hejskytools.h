/*
 * hejskymedia additions to the Nextcloud desktop client:
 *  - NAS status from the "nasstatus" server app, shown in the tray
 *  - quick search across the whole server (Ctrl+Alt+N or Explorer context menu)
 *  - Pro Player comments and review status for a file
 *  - dark look
 */
#pragma once

#include "accountfwd.h"

#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

class QDialog;

namespace OCC {

class HejskyTools : public QObject
{
    Q_OBJECT
public:
    static HejskyTools *instance();
    explicit HejskyTools(QObject *parent = nullptr);
    ~HejskyTools() override;

    [[nodiscard]] QString nasSummary() const { return _nasSummary; }
    [[nodiscard]] int nasLevel() const { return _nasLevel; } // 0 ok, 1 warning, 2 problem, -1 unknown

    void showSearch();
    void showReview(const AccountPtr &account, const QByteArray &fileId, const QString &fileName);

Q_SIGNALS:
    void nasStatusChanged();

private:
    void refreshNasStatus();
    void parseNasStatus(const QByteArray &json);
    void registerHotkey();

    QTimer _nasTimer;
    QString _nasSummary;
    int _nasLevel = -1;
    int _lastNotifiedLevel = 0;
    QPointer<QDialog> _searchDialog;
    class HotkeyFilter *_hotkeyFilter = nullptr;
    static HejskyTools *s_instance;
};

}
