#include <QSystemTrayIcon>
#include <QMenu>
#include <QAction>
#include <QDesktopServices>
#include <QUrl>
#include <QFileInfo>
#include <QDir>

#include <curl/curl.h>

#include "arachneconfigdownloaderapplication.h"
#include "settingsdialog.h"
#include "settings.h"

const QString ArachneConfigDownloaderApplication::USER_CONFIG_API_PATH
    = QString::fromUtf8("/api/openvpn/user_config");

ArachneConfigDownloaderApplication::ArachneConfigDownloaderApplication(int& argc, char** argv)
    : QApplication(argc, argv)
{
#ifdef Q_OS_LINUX
    enableSystemTrayExtension();
#endif

    setOrganizationName(QString::fromUtf8("Claas Nieslony"));
    setOrganizationDomain(QString::fromUtf8("nieslony.at"));
    setApplicationName(QString::fromUtf8("Arachne Config Downloader"));
    setDesktopFileName(QString::fromUtf8("arachne-cdl.desktop"));

    Settings &settings = Settings::getInstance();

    setQuitOnLastWindowClosed(false);

    createTrayIcon();
    if (settings.autoDownload())
        QTimer::singleShot(settings.downloadDeleayMsec(), this, &ArachneConfigDownloaderApplication::onStartup);

    updateLastDownload(settings.lastSuccessfulDownload());
}

void ArachneConfigDownloaderApplication::updateLastDownload(const QDateTime&when)
{
    QLocale locale;
    QString msg = QString::fromUtf8("%1\nLast Configuration Update: %2");
    trayIcon->setToolTip(
        msg
            .arg(qApp->applicationDisplayName())
            .arg(
                when.toSecsSinceEpoch() == 0
                    ? QString::fromUtf8("Never")
                    : when.toLocalTime().toString(locale.dateTimeFormat(QLocale::ShortFormat))
                )
        );
}

void ArachneConfigDownloaderApplication::createTrayIcon()
{
    trayIcon = new QSystemTrayIcon(this);
    setStatusIcon(UNKNOWN);

    QAction *downloadNowAction = new QAction(tr("Download now"), this);
    connect(downloadNowAction, &QAction::triggered, this, &ArachneConfigDownloaderApplication::onDownloadNow);

    QAction *settingsAction = new QAction(tr("Settings..."), this);
    connect(settingsAction, &QAction::triggered, this, &ArachneConfigDownloaderApplication::onSettings);

    QAction *configureArachne = new QAction(tr("Goto Arachne Configuration"), this);
    connect(configureArachne, &QAction::triggered, this, &ArachneConfigDownloaderApplication::onGotoArachneConfiguration);

    QAction *aboutQtAction = new QAction(tr("About Qt"), this);
    connect(aboutQtAction, &QAction::triggered, this, &QApplication::aboutQt);

    QAction *quitAction = new QAction(tr("Quit"), this);
    connect(quitAction, &QAction::triggered, this, QApplication::quit);

    QMenu *menu = new QMenu();
    menu->addAction(downloadNowAction);
    menu->addAction(settingsAction);
    menu->addAction(configureArachne);
    menu->addSeparator();
    menu->addAction(aboutQtAction);
    menu->addAction(quitAction);
    trayIcon->setContextMenu(menu);

    trayIcon->show();
}

void ArachneConfigDownloaderApplication::onSettings()
{
    SettingsDialog dlg;
    dlg.exec();
}

void ArachneConfigDownloaderApplication::onStartup()
{
    Settings &settings = Settings::getInstance();

    onDownloadNow();

    connect(&timer, &QTimer::timeout, this, &ArachneConfigDownloaderApplication::onDownloadNow);
    timer.start(settings.downloadIntervalMsec());
}

QTimer &ArachneConfigDownloaderApplication::downloadTimer()
{
    return timer;
}

void ArachneConfigDownloaderApplication::onGotoArachneConfiguration()
{
    Settings &settings = Settings::getInstance();
    QDesktopServices::openUrl (QUrl(settings.adminServerUrl()));
}

void ArachneConfigDownloaderApplication::setStatusIcon(DownloadStatus status)
{
    QString iconName;

    switch (status) {
        case UNKNOWN:
            iconName = QString::fromUtf8(":/resources/images/ovpncdl-blue.svg");
            break;
        case SUCCESS:
            iconName = QString::fromUtf8(":/resources/images/ovpncdl-green.svg");
            break;
        case OUTDATED:
            iconName = QString::fromUtf8(":/resources/images/ovpncdl-yellow.svg");
            break;
        case FAILED:
            iconName = QString::fromUtf8(":/resources/images/ovpncdl-red.svg");
            break;
    }

        trayIcon->setIcon(QIcon(QIcon(iconName).pixmap(128)));
}

static size_t writeCallback(char *data, size_t size, size_t nmemb,
                            void *userData)
{
    auto *output = static_cast<QByteArray *>(userData);
    const size_t bytes = size * nmemb;
    output->append(data, static_cast<qsizetype>(bytes));
    return bytes;
}

void ArachneConfigDownloaderApplication::writeOvpnConfig(QByteArray &buffer) {
    Settings &settings = Settings::getInstance();
    QString dir = settings.downloadDestination();
    dir.replace(QString::fromUtf8("~"), QDir::homePath());
    QFileInfo fileInfo(dir);
    if (!fileInfo.exists()) {
        QDir d;
        d.mkpath(dir);
    }
    QString fileName = dir + "/Arachne.ovpn";

    qInfo() << "Writing " << fileName;
    QFile f(fileName);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() <<
            "Cannot open " << fileName << ": " <<
            f.errorString();
        return;
    }
    f.write(buffer);
    f.close();

}

void ArachneConfigDownloaderApplication::onDownloadNow()
{
    Settings &settings = Settings::getInstance();
    QString url = settings.adminServerUrl() + ArachneConfigDownloaderApplication::USER_CONFIG_API_PATH;

    switch (settings.downloadType()) {
    case Settings::NETWORK_MANAGER:
        url += QString::fromUtf8("?format=json");
        break;
    case Settings::OVPN:
        break;
    }
    qInfo() << "Getting " << url;

    // curl_global_init(CURL_GLOBAL_DEFAULT);

    CURL* curl = curl_easy_init();
    QByteArray readBuffer;

    if (curl) {
        // URL setzen (QString in C-String umwandeln)
        curl_easy_setopt(curl, CURLOPT_URL, url.toUtf8().constData());

        if (settings.ignoreSslErrors()) {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        }

        // Callback und Zielpuffer festlegen
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);

        // SPNEGO / Kerberos aktivieren
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)CURLAUTH_NEGOTIATE);

        // Wichtig: Leerer Benutzername/Passwort (":"), damit das vorhandene
        // Kerberos-Ticket aus dem Cache (kinit / Windows-Login) genutzt wird
        curl_easy_setopt(curl, CURLOPT_USERPWD, ":");

        // Anfrage ausführen (blockiert den aktuellen Thread!)
        CURLcode res = curl_easy_perform(curl);

        if (res != CURLE_OK) {
            qWarning() <<
                "Cannot download " << url << ": " <<
                curl_easy_strerror(res);
        }
        else {
            switch (settings.downloadType()) {
            case Settings::NETWORK_MANAGER:
                writeNmConfig(readBuffer);
                break;
            case Settings::OVPN:
                writeOvpnConfig(readBuffer);
                break;
            }
            setStatusIcon(SUCCESS);
            trayIcon->showMessage(QString::fromUtf8("Configuration Updataed"),
                                  QString::fromUtf8("OpenVPN Configuration successfully downloaded"));
            settings.touchSuccessfulDownload();
            settings.sync();
            updateLastDownload();
        }

        curl_easy_cleanup(curl);
    }
}
