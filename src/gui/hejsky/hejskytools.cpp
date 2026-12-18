#include "hejskytools.h"

#include "account.h"
#include "accountmanager.h"
#include "accountstate.h"
#include "folder.h"
#include "folderman.h"
#include "networkjobs.h"
#include "systray.h"

#include <QAbstractNativeEventFilter>
#include <QApplication>
#include <QBuffer>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QPushButton>
#include <QStyleHints>
#include <QUrl>
#include <QVBoxLayout>
#include <QXmlStreamReader>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

Q_LOGGING_CATEGORY(lcHejsky, "nextcloud.gui.hejsky", QtInfoMsg)

namespace OCC {

HejskyTools *HejskyTools::s_instance = nullptr;

namespace {

AccountStatePtr firstConnectedAccount()
{
    for (const auto &state : AccountManager::instance()->accounts()) {
        if (state && state->isConnected()) {
            return state;
        }
    }
    return {};
}

QString humanSize(qint64 bytes)
{
    const double gb = bytes / 1000.0 / 1000.0 / 1000.0;
    if (gb >= 1.0) {
        return QString::number(gb, 'f', 1) + QStringLiteral(" GB");
    }
    return QString::number(qRound(bytes / 1000.0 / 1000.0)) + QStringLiteral(" MB");
}

struct DavEntry {
    QString href;
    QMap<QString, QString> props;
};

// Parses a WebDAV multistatus answer into hrefs and their (namespace-less) properties.
QList<DavEntry> parseMultistatus(const QByteArray &xml)
{
    QList<DavEntry> entries;
    QXmlStreamReader reader(xml);
    DavEntry current;
    bool inResponse = false;
    bool inProp = false;
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            const auto name = reader.name().toString();
            if (name == QLatin1String("response")) {
                inResponse = true;
                current = DavEntry();
            } else if (inResponse && name == QLatin1String("href") && !inProp) {
                current.href = QUrl::fromPercentEncoding(reader.readElementText().toUtf8());
            } else if (inResponse && name == QLatin1String("prop")) {
                inProp = true;
            } else if (inProp && name == QLatin1String("resourcetype")) {
                // check for <d:collection/>
                QString type;
                while (!(reader.isEndElement() && reader.name() == QLatin1String("resourcetype")) && !reader.atEnd()) {
                    reader.readNext();
                    if (reader.isStartElement()) {
                        type = reader.name().toString();
                    }
                }
                current.props.insert(QStringLiteral("resourcetype"), type);
            } else if (inProp) {
                current.props.insert(name, reader.readElementText(QXmlStreamReader::IncludeChildElements));
            }
        } else if (reader.isEndElement()) {
            const auto name = reader.name().toString();
            if (name == QLatin1String("prop")) {
                inProp = false;
            } else if (name == QLatin1String("response")) {
                inResponse = false;
                entries.append(current);
            }
        }
    }
    return entries;
}

QString xmlEscape(QString text)
{
    text.replace(QLatin1Char('&'), QLatin1String("&amp;"));
    text.replace(QLatin1Char('<'), QLatin1String("&lt;"));
    text.replace(QLatin1Char('>'), QLatin1String("&gt;"));
    return text;
}

SimpleNetworkJob *davRequest(const AccountPtr &account, const QByteArray &verb, const QUrl &url, const QByteArray &body, const QByteArray &depth, QObject *receiver)
{
    QNetworkRequest req;
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/xml; charset=utf-8"));
    if (!depth.isEmpty()) {
        req.setRawHeader("Depth", depth);
    }
    auto buffer = new QBuffer;
    buffer->setData(body);
    buffer->open(QIODevice::ReadOnly);
    auto job = account->sendRequest(verb, url, req, buffer);
    buffer->setParent(job);
    Q_UNUSED(receiver);
    return job;
}

} // namespace

#ifdef Q_OS_WIN
class HotkeyFilter : public QAbstractNativeEventFilter
{
public:
    static constexpr int hotkeyId = 0x4E43; // "NC"
    bool nativeEventFilter(const QByteArray &, void *message, qintptr *) override
    {
        const auto msg = static_cast<MSG *>(message);
        if (msg && msg->message == WM_HOTKEY && int(msg->wParam) == hotkeyId) {
            if (auto tools = HejskyTools::instance()) {
                QMetaObject::invokeMethod(tools, [tools] { tools->showSearch(); }, Qt::QueuedConnection);
            }
            return true;
        }
        return false;
    }
};
#else
class HotkeyFilter
{
};
#endif

HejskyTools *HejskyTools::instance()
{
    return s_instance;
}

HejskyTools::HejskyTools(QObject *parent)
    : QObject(parent)
{
    s_instance = this;

    // 17: dark look, always
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    qGuiApp->styleHints()->setColorScheme(Qt::ColorScheme::Dark);
#endif

    // 12: NAS status every 5 minutes (the collector on the NAS also runs every 5 minutes)
    _nasTimer.setInterval(5 * 60 * 1000);
    connect(&_nasTimer, &QTimer::timeout, this, &HejskyTools::refreshNasStatus);
    _nasTimer.start();
    QTimer::singleShot(20 * 1000, this, &HejskyTools::refreshNasStatus);

    // 18: global hotkey Ctrl+Alt+N opens the search
    registerHotkey();
}

HejskyTools::~HejskyTools()
{
#ifdef Q_OS_WIN
    if (_hotkeyFilter) {
        UnregisterHotKey(nullptr, HotkeyFilter::hotkeyId);
        qApp->removeNativeEventFilter(_hotkeyFilter);
        delete _hotkeyFilter;
    }
#endif
    if (s_instance == this) {
        s_instance = nullptr;
    }
}

void HejskyTools::registerHotkey()
{
#ifdef Q_OS_WIN
    _hotkeyFilter = new HotkeyFilter;
    qApp->installNativeEventFilter(_hotkeyFilter);
    if (!RegisterHotKey(nullptr, HotkeyFilter::hotkeyId, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'N')) {
        qCWarning(lcHejsky) << "Could not register Ctrl+Alt+N";
    }
#endif
}

// ---------------------------------------------------------------- NAS status

void HejskyTools::refreshNasStatus()
{
    const auto state = firstConnectedAccount();
    if (!state) {
        return;
    }
    const auto account = state->account();
    QUrl url = account->url();
    url.setPath(url.path() + QStringLiteral("/apps/nasstatus/api/status"));
    QNetworkRequest req;
    req.setRawHeader("OCS-APIRequest", "true");
    req.setRawHeader("Accept", "application/json");
    auto job = account->sendRequest("GET", url, req);
    connect(job, &SimpleNetworkJob::finishedSignal, this, [this](QNetworkReply *reply) {
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status != 200) {
            qCInfo(lcHejsky) << "NAS status not available" << status;
            return;
        }
        parseNasStatus(reply->readAll());
    });
}

void HejskyTools::parseNasStatus(const QByteArray &json)
{
    auto root = QJsonDocument::fromJson(json).object();
    if (!root.contains(QStringLiteral("pools")) && root.value(QStringLiteral("data")).isObject()) {
        root = root.value(QStringLiteral("data")).toObject();
    }
    if (!root.contains(QStringLiteral("pools"))) {
        return;
    }

    int level = 0;
    QStringList problems;
    QStringList parts;

    for (const auto &value : root.value(QStringLiteral("pools")).toArray()) {
        const auto pool = value.toObject();
        if (pool.value(QStringLiteral("kind")).toString() == QLatin1String("boot")) {
            continue;
        }
        const auto name = pool.value(QStringLiteral("name")).toString();
        const auto cap = pool.value(QStringLiteral("cap")).toInt();
        const auto health = pool.value(QStringLiteral("health")).toString();
        auto text = QStringLiteral("%1 %2 %").arg(name).arg(cap);
        if (pool.contains(QStringLiteral("ds_avail"))) {
            text += QStringLiteral(" (volno %1)").arg(humanSize(qint64(pool.value(QStringLiteral("ds_avail")).toDouble())));
        }
        parts << text;
        if (health != QLatin1String("ONLINE")) {
            level = 2;
            problems << QStringLiteral("Pool %1: %2").arg(name, health);
        }
        if (cap >= 90) {
            level = qMax(level, 2);
            problems << QStringLiteral("Pool %1 je plný na %2 %").arg(name).arg(cap);
        } else if (cap >= 85) {
            level = qMax(level, 1);
            problems << QStringLiteral("Pool %1 je plný na %2 %").arg(name).arg(cap);
        }
    }

    int maxTemp = 0;
    for (const auto &value : root.value(QStringLiteral("disks")).toArray()) {
        const auto disk = value.toObject();
        maxTemp = qMax(maxTemp, disk.value(QStringLiteral("temp")).toInt());
        if (disk.value(QStringLiteral("smart_ok")).isBool() && !disk.value(QStringLiteral("smart_ok")).toBool()) {
            level = 2;
            problems << QStringLiteral("Disk %1: SMART chyba").arg(disk.value(QStringLiteral("name")).toString());
        }
        if (disk.value(QStringLiteral("realloc")).toInt() > 0 || disk.value(QStringLiteral("pending")).toInt() > 0) {
            level = qMax(level, 1);
            problems << QStringLiteral("Disk %1: vadné sektory").arg(disk.value(QStringLiteral("name")).toString());
        }
    }
    if (maxTemp > 0) {
        parts << QStringLiteral("disky max %1 °C").arg(maxTemp);
        if (maxTemp >= 55) {
            level = qMax(level, 1);
            problems << QStringLiteral("Disky mají %1 °C").arg(maxTemp);
        }
    }

    for (const auto &value : root.value(QStringLiteral("alerts")).toArray()) {
        const auto alert = value.toObject();
        const auto alertLevel = alert.value(QStringLiteral("level")).toString();
        const auto alertText = alert.value(QStringLiteral("text")).toString();
        // the web UI certificate and the app catalog say nothing about the health of the NAS
        if (alertText.contains(QLatin1String("ertificate"), Qt::CaseInsensitive)
            || alertText.contains(QLatin1String("catalog"), Qt::CaseInsensitive)) {
            continue;
        }
        if (alertLevel == QLatin1String("CRITICAL") || alertLevel == QLatin1String("ERROR")) {
            level = 2;
            problems << alert.value(QStringLiteral("text")).toString().left(80);
        }
    }

    const auto collectedAt = qint64(root.value(QStringLiteral("collected_at")).toDouble());
    const auto serverNow = qint64(root.value(QStringLiteral("server_now")).toDouble());
    if (collectedAt > 0 && serverNow - collectedAt > 30 * 60) {
        level = qMax(level, 1);
        problems << QStringLiteral("Data o NASce jsou starší než 30 min");
    }

    const QString prefix = level == 0 ? QStringLiteral("NAS OK") : level == 1 ? QStringLiteral("NAS ⚠") : QStringLiteral("NAS ✖");
    _nasSummary = prefix + QStringLiteral(": ") + parts.join(QStringLiteral(", "));
    if (!problems.isEmpty()) {
        // numbers first, then why it is not OK (the tray tooltip is short)
        _nasSummary += QLatin1Char('\n') + problems.join(QStringLiteral("; ")).left(70);
    }
    qCInfo(lcHejsky) << "NAS status" << level << problems;
    _nasLevel = level;

    if (level > _lastNotifiedLevel && !problems.isEmpty()) {
        Systray::instance()->showMessage(level == 2 ? QStringLiteral("Problém na NASce") : QStringLiteral("Upozornění z NASky"),
            problems.join(QLatin1Char('\n')),
            level == 2 ? QSystemTrayIcon::Critical : QSystemTrayIcon::Warning);
    }
    _lastNotifiedLevel = level;
    Q_EMIT nasStatusChanged();
}

// ---------------------------------------------------------------- 18: search

void HejskyTools::showSearch()
{
    if (_searchDialog) {
        _searchDialog->show();
        _searchDialog->raise();
        _searchDialog->activateWindow();
        return;
    }

    auto dialog = new QDialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Hledat na NASce"));
    dialog->resize(720, 480);
    auto layout = new QVBoxLayout(dialog);
    auto edit = new QLineEdit(dialog);
    edit->setPlaceholderText(QStringLiteral("Název souboru nebo složky… (Enter = otevřít)"));
    auto info = new QLabel(QStringLiteral("Hledá v celém Nextcloudu, i v nestažených souborech."), dialog);
    auto list = new QListWidget(dialog);
    layout->addWidget(edit);
    layout->addWidget(info);
    layout->addWidget(list);
    _searchDialog = dialog;

    auto debounce = new QTimer(dialog);
    debounce->setSingleShot(true);
    debounce->setInterval(300);

    auto runSearch = [edit, list, info, dialog]() {
        const auto term = edit->text().trimmed();
        list->clear();
        if (term.size() < 2) {
            info->setText(QStringLiteral("Napiš aspoň 2 znaky."));
            return;
        }
        const auto state = firstConnectedAccount();
        if (!state) {
            info->setText(QStringLiteral("Nejsi připojený k serveru."));
            return;
        }
        const auto account = state->account();
        info->setText(QStringLiteral("Hledám…"));
        const auto user = account->davUser();
        const auto body = QStringLiteral(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<d:searchrequest xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\">"
            "<d:basicsearch>"
            "<d:select><d:prop><d:displayname/><oc:fileid/><d:getcontentlength/><oc:size/><d:resourcetype/><d:getlastmodified/></d:prop></d:select>"
            "<d:from><d:scope><d:href>/files/%1</d:href><d:depth>infinity</d:depth></d:scope></d:from>"
            "<d:where><d:like><d:prop><d:displayname/></d:prop><d:literal>%%2%</d:literal></d:like></d:where>"
            "<d:orderby><d:order><d:prop><d:getlastmodified/></d:prop><d:descending/></d:order></d:orderby>"
            "<d:limit><d:nresults>200</d:nresults></d:limit>"
            "</d:basicsearch></d:searchrequest>")
                              .arg(xmlEscape(user), xmlEscape(term));
        QUrl url = account->url();
        url.setPath(url.path() + QStringLiteral("/remote.php/dav/"));
        auto job = davRequest(account, "SEARCH", url, body.toUtf8(), {}, dialog);
        QPointer<QListWidget> listPtr(list);
        QPointer<QLabel> infoPtr(info);
        QPointer<QLineEdit> editPtr(edit);
        QObject::connect(job, &SimpleNetworkJob::finishedSignal, dialog, [listPtr, infoPtr, editPtr, term, account, user](QNetworkReply *reply) {
            if (!listPtr || !editPtr || editPtr->text().trimmed() != term) {
                return; // outdated answer
            }
            const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status != 207) {
                infoPtr->setText(QStringLiteral("Hledání selhalo (HTTP %1).").arg(status));
                return;
            }
            const auto prefix = QStringLiteral("/remote.php/dav/files/%1").arg(user);
            const auto entries = parseMultistatus(reply->readAll());
            for (const auto &entry : entries) {
                auto href = entry.href;
                const auto at = href.indexOf(prefix);
                if (at < 0) {
                    continue;
                }
                auto remotePath = href.mid(at + prefix.size());
                const bool isDir = entry.props.value(QStringLiteral("resourcetype")) == QLatin1String("collection");
                if (remotePath.endsWith(QLatin1Char('/'))) {
                    remotePath.chop(1);
                }
                if (remotePath.isEmpty()) {
                    continue;
                }
                const QFileInfo fi(remotePath);
                const auto size = entry.props.value(QStringLiteral("size"), entry.props.value(QStringLiteral("getcontentlength"))).toLongLong();
                QString text = (isDir ? QStringLiteral("📁 ") : QStringLiteral("📄 ")) + fi.fileName() + QStringLiteral("    ") + fi.path();
                if (!isDir && size > 0) {
                    text += QStringLiteral("    ") + humanSize(size);
                }
                auto item = new QListWidgetItem(text, listPtr);
                item->setData(Qt::UserRole, remotePath);
                item->setData(Qt::UserRole + 1, entry.props.value(QStringLiteral("fileid")));
            }
            infoPtr->setText(listPtr->count() == 0 ? QStringLiteral("Nic nenalezeno.")
                                                   : QStringLiteral("Nalezeno %1. Dvojklik nebo Enter = ukázat v Průzkumníku.").arg(listPtr->count()));
            if (listPtr->count() > 0) {
                listPtr->setCurrentRow(0);
            }
        });
    };

    QObject::connect(edit, &QLineEdit::textChanged, debounce, [debounce] { debounce->start(); });
    QObject::connect(debounce, &QTimer::timeout, dialog, runSearch);

    auto openItem = [list]() {
        const auto item = list->currentItem();
        if (!item) {
            return;
        }
        const auto remotePath = item->data(Qt::UserRole).toString();
        // find the local copy (a placeholder is enough) in a sync folder
        for (const auto folder : FolderMan::instance()->map()) {
            if (!folder) {
                continue;
            }
            auto folderRemote = folder->remotePath();
            if (!folderRemote.endsWith(QLatin1Char('/'))) {
                folderRemote += QLatin1Char('/');
            }
            const QString withSlash = remotePath + QLatin1Char('/');
            if (!withSlash.startsWith(folderRemote) && folderRemote != QLatin1String("/")) {
                continue;
            }
            const auto relative = remotePath.mid(folderRemote.size() - 1);
            const auto localPath = QDir::cleanPath(folder->path() + relative);
            if (QFileInfo::exists(localPath)) {
#ifdef Q_OS_WIN
                QProcess::startDetached(QStringLiteral("explorer.exe"), {QStringLiteral("/select,"), QDir::toNativeSeparators(localPath)});
#else
                QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(localPath).path()));
#endif
                return;
            }
        }
        // not in any sync folder: open it in the browser
        const auto state = firstConnectedAccount();
        const auto fileId = item->data(Qt::UserRole + 1).toString();
        if (state && !fileId.isEmpty()) {
            QDesktopServices::openUrl(state->account()->internalLinkUrl(fileId.toUtf8()));
        }
    };
    QObject::connect(list, &QListWidget::itemDoubleClicked, dialog, openItem);
    QObject::connect(edit, &QLineEdit::returnPressed, dialog, openItem);

    dialog->show();
    dialog->raise();
    dialog->activateWindow();
    edit->setFocus();
}

// ---------------------------------------------------------------- 9: comments + status

void HejskyTools::showReview(const AccountPtr &account, const QByteArray &fileId, const QString &fileName)
{
    auto dialog = new QDialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Komentáře a stav – %1").arg(fileName));
    dialog->resize(620, 460);
    auto layout = new QVBoxLayout(dialog);
    auto status = new QLabel(QStringLiteral("Stav: načítám…"), dialog);
    auto font = status->font();
    font.setBold(true);
    font.setPointSizeF(font.pointSizeF() * 1.2);
    status->setFont(font);
    auto list = new QListWidget(dialog);
    list->setWordWrap(true);
    auto open = new QPushButton(QStringLiteral("Otevřít v Pro Playeru"), dialog);
    layout->addWidget(status);
    layout->addWidget(list);
    layout->addWidget(open);

    const auto link = account->internalLinkUrl(fileId);
    QObject::connect(open, &QPushButton::clicked, dialog, [link] { QDesktopServices::openUrl(link); });
    QObject::connect(list, &QListWidget::itemDoubleClicked, dialog, [link] { QDesktopServices::openUrl(link); });

    QPointer<QLabel> statusPtr(status);
    QPointer<QListWidget> listPtr(list);

    // review status = system tags on the file
    {
        QUrl url = account->url();
        url.setPath(url.path() + QStringLiteral("/remote.php/dav/systemtags-relations/files/%1").arg(QString::fromUtf8(fileId)));
        const auto body = QByteArrayLiteral("<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:prop><oc:display-name/></d:prop></d:propfind>");
        auto job = davRequest(account, "PROPFIND", url, body, "1", dialog);
        QObject::connect(job, &SimpleNetworkJob::finishedSignal, dialog, [statusPtr](QNetworkReply *reply) {
            if (!statusPtr) {
                return;
            }
            QStringList tags;
            for (const auto &entry : parseMultistatus(reply->readAll())) {
                const auto name = entry.props.value(QStringLiteral("display-name"));
                if (!name.isEmpty()) {
                    tags << name;
                }
            }
            QString state = QStringLiteral("bez stavu");
            for (const auto &tag : std::as_const(tags)) {
                if (tag.contains(QLatin1String("pprov"), Qt::CaseInsensitive) || tag.contains(QLatin1String("schvál"), Qt::CaseInsensitive)) {
                    state = QStringLiteral("✅ Schváleno");
                } else if (tag.contains(QLatin1String("change"), Qt::CaseInsensitive) || tag.contains(QLatin1String("oprav"), Qt::CaseInsensitive)
                           || tag.contains(QLatin1String("repair"), Qt::CaseInsensitive)) {
                    state = QStringLiteral("🔧 Potřebuje opravy");
                }
            }
            statusPtr->setText(QStringLiteral("Stav: %1%2").arg(state, tags.isEmpty() ? QString() : QStringLiteral("   (štítky: %1)").arg(tags.join(QStringLiteral(", ")))));
        });
    }

    // comments
    {
        QUrl url = account->url();
        url.setPath(url.path() + QStringLiteral("/remote.php/dav/comments/files/%1").arg(QString::fromUtf8(fileId)));
        const auto body = QByteArrayLiteral("<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:prop>"
                                            "<oc:id/><oc:message/><oc:actorDisplayName/><oc:creationDateTime/><oc:objectType/></d:prop></d:propfind>");
        auto job = davRequest(account, "PROPFIND", url, body, "1", dialog);
        QObject::connect(job, &SimpleNetworkJob::finishedSignal, dialog, [listPtr](QNetworkReply *reply) {
            if (!listPtr) {
                return;
            }
            struct Comment {
                QDateTime when;
                QString text;
            };
            QList<Comment> comments;
            for (const auto &entry : parseMultistatus(reply->readAll())) {
                const auto message = entry.props.value(QStringLiteral("message"));
                if (message.isEmpty()) {
                    continue;
                }
                const auto when = QDateTime::fromString(entry.props.value(QStringLiteral("creationDateTime")), Qt::RFC2822Date);
                const auto who = entry.props.value(QStringLiteral("actorDisplayName"));
                comments.append({when, QStringLiteral("%1 · %2\n%3").arg(who, when.isValid() ? when.toLocalTime().toString(QStringLiteral("d. M. HH:mm")) : QString(), message)});
            }
            std::sort(comments.begin(), comments.end(), [](const Comment &a, const Comment &b) { return a.when < b.when; });
            for (const auto &comment : std::as_const(comments)) {
                listPtr->addItem(comment.text);
            }
            if (comments.isEmpty()) {
                listPtr->addItem(QStringLiteral("Zatím žádné komentáře."));
            }
        });
    }

    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

}
