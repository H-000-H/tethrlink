#include "autostart.hh"
#include "mainwindow.hh"
#include "ui/server_theme.hh"
#include "updater.hh"

#include <QApplication>
#include <QCommandLineParser>
#include <QEventLoop>
#include <QIcon>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QStyleHints>
#include <QTimer>
#include <cstdio>

#ifndef TETHRLINK_VERSION
#define TETHRLINK_VERSION "0.0.0"
#endif

int main(int argc, char **argv)
{
    // --version 必须在 QApplication 之前处理：无显示环境也能用于自升级后的版本校验。
    for (int i = 1; i < argc; ++i)
    {
        if (QString::fromLocal8Bit(argv[i]) == QStringLiteral("--version")
            || QString::fromLocal8Bit(argv[i]) == QStringLiteral("-v"))
        {
            std::printf("TethrLink Server %s\n", TETHRLINK_VERSION);
            return 0;
        }
    }
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("TethrLink Server"));
    app.setOrganizationName(QStringLiteral("tethrlink"));
    app.setWindowIcon(QIcon(QStringLiteral(":/tethrlink-server.png")));
    tl::sui::applySaved(app);
    QObject::connect(app.styleHints(), &QStyleHints::colorSchemeChanged, &app,
                     [](Qt::ColorScheme) { tl::sui::applySaved(*qApp); });

    QCommandLineParser parser;
    parser.addHelpOption();
    QCommandLineOption shot(QStringLiteral("screenshot"), QStringLiteral("N 秒后截图并退出"),
                            QStringLiteral("path"));
    QCommandLineOption secs(QStringLiteral("seconds"), QStringLiteral("运行秒数"),
                            QStringLiteral("n"), QStringLiteral("6"));
    QCommandLineOption page(QStringLiteral("page"), QStringLiteral("启动分区 0..5（5=远控电脑）"),
                            QStringLiteral("n"), QStringLiteral("0"));
    QCommandLineOption connectArg(
        QStringLiteral("connect"),
        QStringLiteral("启动后直接连接远端主机（格式 host 或 host:port）"),
        QStringLiteral("host[:port]"));
    QCommandLineOption pskArg(QStringLiteral("psk"),
                              QStringLiteral("配合 --connect 使用的配对密钥"),
                              QStringLiteral("key"));
    QCommandLineOption noBackend(QStringLiteral("no-backend"),
                                 QStringLiteral("纯界面预览，不启动后端进程"));
    QCommandLineOption autoStart(QStringLiteral("autostart"),
                                 QStringLiteral("已废弃：服务启动即自动开启"));
    QCommandLineOption checkUpdate(QStringLiteral("check-update"),
                                   QStringLiteral("检查 GitHub 是否有新版本后退出"));
    QCommandLineOption selfUpdate(
        QStringLiteral("self-update"),
        QStringLiteral("检查并自动安装新版本（可与 --check-update 同用）"));
    QCommandLineOption noUpdate(QStringLiteral("no-auto-update"),
                                QStringLiteral("本次启动不自动检查更新"));
    QCommandLineOption enableAutostart(QStringLiteral("enable-autostart"),
                                       QStringLiteral("开启开机自启动（锁屏可运行）后退出"));
    QCommandLineOption disableAutostart(QStringLiteral("disable-autostart"),
                                        QStringLiteral("关闭开机自启动后退出"));
    QCommandLineOption statusAutostart(QStringLiteral("autostart-status"),
                                       QStringLiteral("查看开机自启动状态后退出"));
    QCommandLineOption launchedByAutostart(QStringLiteral("autostart"),
                                           QStringLiteral("由开机自启动拉起（正常启动服务端）"));
    parser.addOptions({shot, secs, page, connectArg, pskArg, noBackend, autoStart, checkUpdate,
                       selfUpdate, noUpdate, enableAutostart, disableAutostart, statusAutostart,
                       launchedByAutostart});
    parser.process(app);

    if (parser.isSet(enableAutostart) || parser.isSet(disableAutostart)
        || parser.isSet(statusAutostart))
    {
        const bool wantEnable = parser.isSet(enableAutostart);
        const bool wantDisable = parser.isSet(disableAutostart);
        if (parser.isSet(statusAutostart) && !wantEnable && !wantDisable)
        {
            std::printf("autostart: %s\n", tl::autostart::statusText().toLocal8Bit().constData());
            return 0;
        }
        QString err;
        const bool ok = wantEnable ? tl::autostart::enable(&err) : tl::autostart::disable(&err);
        if (!ok)
        {
            std::fprintf(stderr, "%s\n", err.toLocal8Bit().constData());
            return 1;
        }
        std::printf("autostart: %s\n", tl::autostart::statusText().toLocal8Bit().constData());
        return 0;
    }

    if (parser.isSet(noBackend))
        qputenv("TETHRLINK_UI_PREVIEW", "1");

    tl::Updater updater;
    const bool cliCheck = parser.isSet(checkUpdate) || parser.isSet(selfUpdate);
    if (cliCheck)
    {
        // 命令行检查/升级模式不创建主窗口，避免启动后端与界面带来的收尾问题。
        QObject::connect(&updater, &tl::Updater::logLine, &app, [](const QString &line) {
            std::fprintf(stderr, "[updater] %s\n", line.toLocal8Bit().constData());
            std::fflush(stderr);
        });
        QEventLoop loop;
        QObject::connect(&updater, &tl::Updater::finished, &loop, &QEventLoop::quit);
        updater.check(parser.isSet(selfUpdate), false);
        loop.exec();
        const auto &res = updater.lastResult();
        std::printf("%s\n", res.message.toLocal8Bit().constData());
        std::fflush(stdout);
        return res.ok ? 0 : 1;
    }

    tl::ServerWindow w;
    w.setWindowTitle(QStringLiteral("TethrLink v") + tl::Updater::currentVersion());
    w.resize(1060, 780);
    w.show();
    if (parser.isSet(connectArg))
    {
        const QString raw = parser.value(connectArg).trimmed();
        QString host = raw;
        quint16 port = 51137;
        if (raw.count(QLatin1Char(':')) == 1)
        {
            host = raw.section(QLatin1Char(':'), 0, 0).trimmed();
            const int p = raw.section(QLatin1Char(':'), 1, 1).toInt();
            if (p >= 1024 && p <= 65535)
                port = quint16(p);
        }
        w.connectRemote(host, port, parser.value(pskArg).toUtf8());
    }
    else
    {
        w.setSection(parser.value(page).toInt());
    }
    QObject::connect(&updater, &tl::Updater::logLine, &w, [&w](const QString &line) {
        qInfo("[updater] %s", qPrintable(line));
        w.appendExternalLog(line);
    });

    bool manualUpdateCheck = false;
    QObject::connect(
        &updater, &tl::Updater::finished, &w,
        [&w, &updater, &manualUpdateCheck](const tl::Updater::Result &r) {
            w.setUpdaterBusy(false);
            w.setUpdateStatus(r.message);
            const bool isManual = manualUpdateCheck;
            manualUpdateCheck = false;
            // 只在“仅检查”结果上弹选择框；真正安装完成后不再重复提示。
            if (!r.ok || !r.updateAvailable || r.updated || r.latestVersion.isEmpty())
                return;
            QSettings pref(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
            if (!isManual
                && pref.value(QStringLiteral("skipped_update_version")).toString()
                       == r.latestVersion)
            {
                w.setUpdateStatus(QStringLiteral("发现新版本 v") + r.latestVersion
                                  + QStringLiteral("（已跳过，可在设置里手动检查）"));
                return;
            }
            QMessageBox box(&w);
            box.setWindowTitle(QStringLiteral("发现新版本"));
            box.setText(QStringLiteral("发现新版本 v") + r.latestVersion
                        + QStringLiteral("（当前 v") + tl::Updater::currentVersion()
                        + QStringLiteral("）"));
            box.setInformativeText(
                QStringLiteral("是否现在下载校验并安装？安装完成后会自动重启服务端。"));
            auto *nowBtn = box.addButton(QStringLiteral("立即更新"), QMessageBox::AcceptRole);
            auto *skipBtn =
                box.addButton(QStringLiteral("跳过此版本"), QMessageBox::DestructiveRole);
            auto *laterBtn = box.addButton(QStringLiteral("暂不更新"), QMessageBox::RejectRole);
            box.setDefaultButton(nowBtn);
            box.exec();
            if (box.clickedButton() == nowBtn)
            {
                w.setUpdaterBusy(true);
                updater.check(true, true);
            }
            else if (box.clickedButton() == skipBtn)
            {
                pref.setValue(QStringLiteral("skipped_update_version"), r.latestVersion);
                w.setUpdateStatus(QStringLiteral("已跳过新版本 v") + r.latestVersion);
            }
            else if (box.clickedButton() == laterBtn)
            {
                w.setUpdateStatus(QStringLiteral("发现新版本 v") + r.latestVersion
                                  + QStringLiteral("（暂不更新）"));
            }
        });
    if (!parser.isSet(noUpdate))
    {
        QObject::connect(&w, &tl::ServerWindow::checkUpdateRequested, &updater,
                         [&updater, &w, &manualUpdateCheck] {
                             manualUpdateCheck = true;
                             w.setUpdaterBusy(true);
                             // 只检查不安装，由 finished 回调弹出选择框，用户选“立即更新”才升级。
                             updater.check(false, false);
                         });
        QObject::connect(&updater, &tl::Updater::restartRequested, &app, [&app] {
            QStringList args = app.arguments();
            if (!args.isEmpty())
                args.removeAt(0);
            args.removeAll(QStringLiteral("--check-update"));
            args.removeAll(QStringLiteral("--self-update"));
            QProcess::startDetached(app.applicationFilePath(), args);
            app.quit();
        });
        QObject::connect(&updater, &tl::Updater::quitRequested, &app, &QCoreApplication::quit);
        QTimer::singleShot(8000, &updater, [&updater, &w] {
            w.setUpdaterBusy(true);
            // 启动自动检查只提示，不默认下载/覆盖升级。
            updater.check(false, false);
        });
    }

    if (parser.isSet(shot))
    {
        QTimer::singleShot(parser.value(secs).toInt() * 1000, &w, [&w, &parser, shot] {
            w.grab().save(parser.value(shot));
            qInfo("[tethrlink-server] 已保存截图 %s", qPrintable(parser.value(shot)));
            qApp->quit();
        });
    }
    return app.exec();
}
