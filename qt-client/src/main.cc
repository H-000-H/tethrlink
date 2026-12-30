#include "core/netcheck.hh"
#include "mainwindow.hh"
#include "ui/theme.hh"

#include <QApplication>
#include <QCommandLineParser>
#include <QTimer>

#include <cstdio>
#include <print>

#ifdef _WIN32
#include <windows.h>
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    /**
     * Windows 控制台默认是代码页 936，qInfo 的本地 8 位编码在 UTF-8 终端里是乱码。
     * 直接切成 UTF-8：Windows Terminal / VS Code 都能正常显示中文。
     */
    SetConsoleOutputCP(CP_UTF8);
#endif
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("TethrLink Qt"));
    app.setOrganizationName(QStringLiteral("tethrlink"));
    tl::theme::apply(app);

    QCommandLineParser parser;
    parser.addHelpOption();
    QCommandLineOption connectOpt(QStringLiteral("connect"),
                                  QStringLiteral("启动后直接连接，格式 host:port"),
                                  QStringLiteral("addr"));
    QCommandLineOption pskOpt(QStringLiteral("psk"), QStringLiteral("预共享密钥"),
                              QStringLiteral("psk"));
    QCommandLineOption shotOpt(QStringLiteral("screenshot"),
                               QStringLiteral("N 秒后截图到文件并退出"), QStringLiteral("path"));
    QCommandLineOption secsOpt(QStringLiteral("seconds"), QStringLiteral("运行秒数"),
                               QStringLiteral("n"), QStringLiteral("8"));
    QCommandLineOption testClipOpt(QStringLiteral("testclip"),
                                   QStringLiteral("4 秒后写一段文本到本地剪贴板（自检上行）"));
    QCommandLineOption testPtrOpt(QStringLiteral("testpointer"),
                                  QStringLiteral("4 秒后在角落抖动指针（自检 damage）"));
    QCommandLineOption testFsOpt(QStringLiteral("testfs"),
                                 QStringLiteral("3 秒后进全屏、5 秒后退出（自检）"));
    QCommandLineOption testKeysOpt(QStringLiteral("testkeys"),
                                   QStringLiteral("连接后发一串 Ctrl+C 自检按键"));
    /**
     * 不用带值的选项：QCommandLineOption 的"可选值"并不存在（不给值就报
     * Missing value），要指定地址就配 --connect 一起用。
     */
    QCommandLineOption netcheckOpt(QStringLiteral("netcheck"),
                                   QStringLiteral("打印本机链路并扫描所在 /24（诊断用）"));
    QCommandLineOption pageOpt(QStringLiteral("page"), QStringLiteral("启动分区 0..5"),
                               QStringLiteral("n"), QStringLiteral("0"));
    parser.addOptions({connectOpt, pskOpt, shotOpt, secsOpt, pageOpt, testKeysOpt, testFsOpt,
                       testPtrOpt, testClipOpt, netcheckOpt});
    parser.process(app);

    /**
     * 诊断入口：不建窗口，只打印链路 + 扫 /24。Windows 上首先跑这个确认
     * QNetworkInterface 的网卡命名判断对不对。
     */
    if (parser.isSet(netcheckOpt))
    {
        // 直接往 stderr 写 UTF-8：qInfo 走的是"本地 8 位编码"，在 Windows 上
        // 由代码页决定，Wine 的 locale 又常常是 C —— 中文会全变成问号。
        // 这个入口是给人看的诊断输出，不跟着日志系统走更省事。
        auto say = [](const QString &s) {
            const QByteArray u = s.toUtf8();
            std::println(stderr, "{}", u.constData());
        };

        say(QStringLiteral("本机链路："));
        QString target;
        if (parser.isSet(connectOpt))
            target = tl::stripPort(parser.value(connectOpt));
        for (const tl::NetLink &l : tl::localLinks())
        {
            say(QStringLiteral("  %1  %2  %3")
                    .arg(l.kindName(), -10)
                    .arg(l.addr, -18)
                    .arg(l.iface));
            if (target.isEmpty() && l.kind != tl::NetLink::Loopback)
                target = l.addr;
        }
        if (target.isEmpty())
        {
            say(QStringLiteral("没有可扫描的地址"));
            return 2;
        }
        say(QStringLiteral("扫描 %1 所在网段…").arg(target));
        auto *sc = new tl::SubnetScanner(&app);
        QObject::connect(sc, &tl::SubnetScanner::found, &app, [say](const QString &ip) {
            say(QStringLiteral("  找到服务端: %1").arg(ip));
        });
        QObject::connect(sc, &tl::SubnetScanner::finished, &app, [&app, say](int n) {
            say(QStringLiteral("扫描完成，共 %1 个").arg(n));
            app.quit();
        });
        sc->scan(target, 51137);
        return app.exec();
    }

    tl::MainWindow w;
    w.setWindowTitle(QStringLiteral("TethrLink — Qt 客户端"));
    w.resize(1280, 820);
    w.show();
    w.setSection(parser.value(pageOpt).toInt());

    if (parser.isSet(connectOpt))
    {
        const QString spec = parser.value(connectOpt);
        const int colon = spec.lastIndexOf(':');
        const QString host = colon > 0 ? spec.left(colon) : spec;
        const quint16 port = colon > 0 ? quint16(spec.mid(colon + 1).toUShort()) : 51137;
        QTimer::singleShot(300, &w, [&w, host, port, pskOpt, &parser] {
            w.autoConnect(host, port, parser.value(pskOpt).toUtf8());
        });
    }

    if (parser.isSet(testFsOpt))
    {
        QTimer::singleShot(3000, &w, [&w] {
            w.setSection(5);
            w.ensureViewer();
        });
        QTimer::singleShot(5000, &w, [&w] { w.closeViewer(); });
    }

    if (parser.isSet(testClipOpt))
        QTimer::singleShot(4000, &w, [&w] { w.sendTestClipboard(); });

    if (parser.isSet(testPtrOpt))
        QTimer::singleShot(4000, &w, [&w] { w.sendTestPointer(); });

    if (parser.isSet(testKeysOpt))
        QTimer::singleShot(4500, &w, [&w] { w.sendTestKeys(); });

    if (parser.isSet(shotOpt))
    {
        const int secs = parser.value(secsOpt).toInt();
        QTimer::singleShot(secs * 1000, &w, [&w, shotOpt, &parser] {
            w.grab().save(parser.value(shotOpt));
            qInfo("[qt-client] 已保存截图 %s", qPrintable(parser.value(shotOpt)));
            qApp->quit();
        });
    }
    else if (parser.isSet(connectOpt) && parser.isSet(secsOpt))
    {
        QTimer::singleShot(parser.value(secsOpt).toInt() * 1000, qApp, &QCoreApplication::quit);
    }

    return app.exec();
}
