#include "mainwindow.hh"

#include <QApplication>

#include "core/control.hh"
#include "ui/page_helpers.hh"
#include "ui/pages_client.hh"
#include "ui/qrcode.hh"
#include "ui/server_theme.hh"
#include "ui/server_widgets.hh"

#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>

namespace tl
{
    namespace
    {
        const QString kNames[] = {QStringLiteral("概览"), QStringLiteral("画面"),
                                  QStringLiteral("输入"), QStringLiteral("配对"),
                                  QStringLiteral("诊断")};
    }  // namespace

    ServerWindow::ServerWindow(QWidget *parent) : QMainWindow(parent)
    {
        control_ = new Control(this);
        const bool preview = qEnvironmentVariableIsSet("TETHRLINK_UI_PREVIEW");

        connect(control_, &Control::ready, this, [this](const QString &psk, int port, bool touch) {
            pskEdit_->setText(psk);
            {
                const QSignalBlocker b(portSpin_);
#ifdef _WIN32
                portSpin_->setValue(port ? port : 8765);
#else
                portSpin_->setValue(port ? port : 51137);
#endif
            }
            refreshPairing();
            {
                const QSignalBlocker b(touchSwitch_);
                touchSwitch_->setChecked(touch);
            }
            if (!qEnvironmentVariableIsSet("TETHRLINK_UI_PREVIEW"))
            {
                // 每次后端就绪（含锁屏解锁后自动重建）都重新下发开始指令。
                autoStarted_ = true;
                control_->startService();
            }
        });
        connect(control_, &Control::stateChanged, this, &ServerWindow::updateState);
        connect(control_, &Control::configReceived, this, &ServerWindow::syncConfig);
        connect(control_, &Control::logLine, this,
                [this](const QString &line) { appendLog(line); });
        connect(control_, &Control::pskChanged, this, [this](const QString &psk) {
            pskEdit_->setText(psk);
            refreshPairing();
        });
        connect(control_, &Control::backendFailed, this, [this](const QString &why) {
            appendLog(why);
            if (stateLabel_)
                stateLabel_->setText(QStringLiteral("后端未就绪"));
        });
        connect(control_, &Control::privacyChanged, this, [this](bool on) {
            if (!privacySwitch_ || privacySwitch_->isChecked() == on)
                return;
            const QSignalBlocker b(privacySwitch_);
            privacySwitch_->setChecked(on);
            refreshPrivacyHint();
        });

        {
            const QString dir = QDir::homePath() + QStringLiteral("/.local/state/tethrlink");
            QDir().mkpath(dir);
            logFile_.set_path((dir + QStringLiteral("/gui.log")).toStdString());
            logFile_.set_limit(4u * 1024u * 1024u);
            logFile_.open();
        }
        {
            QSettings pref(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
            logTime_ = pref.value(QStringLiteral("log/showTime"), true).toBool();
        }

        buildShell();
        buildPages();

        if (preview)
        {
            pskEdit_->setText(QStringLiteral("demo-psk-7f3a91c2e4b8"));
            portSpin_->setValue(51137);
            appendLog(QStringLiteral("[ui-preview] 预览模式：未启动后端进程"));
            appendLog(QStringLiteral("示例日志：stream pipeline ready, h264 1920x1080@60"));
            refreshPairing();
        }
        else
        {
            if (!pendingConfig_.isEmpty())
                syncConfig(pendingConfig_);
            control_->startBackend();
        }

        setRunning(false);
    }

    void ServerWindow::buildShell()
    {
        root_ = new QWidget;
        root_->setObjectName(QStringLiteral("root"));
        root_->setAttribute(Qt::WA_StyledBackground, true);
        setCentralWidget(root_);

        auto *rootLay = new QHBoxLayout(root_);
        rootLay->setContentsMargins(0, 0, 0, 0);
        rootLay->setSpacing(0);

        // ── iPadOS Split View 宽侧栏（216px，对齐 Android ConnectionScreen_Teth）──
        auto *side = new QWidget;
        side->setObjectName(QStringLiteral("sidebar"));
        side->setAttribute(Qt::WA_StyledBackground, true);
        side->setFixedWidth(216);
        auto *sv = new QVBoxLayout(side);
        sv->setContentsMargins(12, 22, 12, 16);
        sv->setSpacing(2);

        {
            auto *brandHost = new QWidget;
            auto *bh = new QHBoxLayout(brandHost);
            bh->setContentsMargins(8, 0, 4, 18);
            auto *bt = new QLabel(QStringLiteral("TethrLink"), brandHost);
            bt->setObjectName(QStringLiteral("brandTitle"));
            bh->addWidget(bt, 1);
            bh->addWidget(
                new ui::Chip(QStringLiteral("桌面端"), ui::Chip::Tone::Neutral, brandHost), 0,
                Qt::AlignVCenter);
            sv->addWidget(brandHost);
        }

        auto addSideCap = [side, sv](const QString &text, int topPad) {
            auto *cap = new QLabel(text, side);
            cap->setObjectName(QStringLiteral("statCaption"));
            cap->setContentsMargins(10, topPad, 8, 4);
            sv->addWidget(cap);
        };

        addSideCap(QStringLiteral("本机共享"), 0);
        const ui::Icon dummyIcons[] = {ui::Icon::Overview, ui::Icon::Display, ui::Icon::Input,
                                       ui::Icon::Key, ui::Icon::Pulse};
        for (int i = 0; i < 5; ++i)
        {
            auto *b = new ui::NavButton(dummyIcons[i], kNames[i], side);
            sv->addWidget(b);
            nav_.append(b);
            connect(b, &QAbstractButton::clicked, this, [this, i] { switchSection(i); });
        }

        addSideCap(QStringLiteral("远程控制"), 14);
        {
            auto *cb = new ui::NavButton(ui::Icon::Play, QStringLiteral("远控电脑"), side);
            sv->addWidget(cb);
            nav_.append(cb);
            connect(cb, &QAbstractButton::clicked, this, [this] { switchSection(5); });
        }
        sv->addStretch(1);

        themeBtn_ = new QPushButton(side);
        themeBtn_->setObjectName(QStringLiteral("ghost"));
        themeBtn_->setCursor(Qt::PointingHandCursor);
        updateThemeBtnText();
        connect(themeBtn_, &QPushButton::clicked, this, [this] {
            const bool nowDark = sui::isDark();
            sui::saveMode(nowDark ? QStringLiteral("light") : QStringLiteral("dark"));
            if (auto *app = qobject_cast<QApplication *>(QCoreApplication::instance()))
                sui::applySaved(*app);
            updateThemeBtnText();
        });
        sv->addWidget(themeBtn_);
        sv->addSpacing(10);

        // 侧栏底部状态小卡（替代跨整窗的底部状态栏）
        {
            auto *footCard = new QFrame;
            footCard->setObjectName(QStringLiteral("cardFlat"));
            footCard->setAttribute(Qt::WA_StyledBackground, true);
            auto *fv = new QVBoxLayout(footCard);
            fv->setContentsMargins(12, 10, 12, 10);
            fv->setSpacing(4);
            auto *cap = new QLabel(QStringLiteral("服务状态"), footCard);
            cap->setObjectName(QStringLiteral("statCaption"));
            status_ = new QLabel(footCard);
            status_->setObjectName(QStringLiteral("muted"));
            status_->setWordWrap(true);
            status_->setTextFormat(Qt::RichText);
            status_->setText(QStringLiteral("<span style='color:#8E8E93'>&#9679;</span> 未启动"));
            fv->addWidget(cap);
            fv->addWidget(status_);
            sv->addWidget(footCard);
        }
        rootLay->addWidget(side);

        // ── 右侧滚动内容列（各页自带大标题）────────────────────────────────────
        auto *contentHost = new QWidget;
        contentHost->setObjectName(QStringLiteral("contentHost"));
        contentHost->setAttribute(Qt::WA_StyledBackground, true);
        auto *cl = new QVBoxLayout(contentHost);
        cl->setContentsMargins(0, 0, 0, 0);
        cl->setSpacing(0);

        stack_ = new QStackedWidget;
        cl->addWidget(stack_);
        rootLay->addWidget(contentHost, 1);
    }

    void ServerWindow::buildPages()
    {
        buildOverviewPage();
        buildVideoPage();
        buildInputPage();
        buildPairingPage();
        buildDiagPage();
        buildClientPage();

        switchSection(0);
        refreshPairing();
    }

    void ServerWindow::buildClientPage()
    {
        clientPage_ = new ClientWorkspace(stack_);
        connect(clientPage_, &ClientWorkspace::logLine, this,
                [this](const QString &line) { appendLog(line); });
        stack_->addWidget(clientPage_);
    }

    void ServerWindow::connectRemote(const QString &host, quint16 port, const QByteArray &psk)
    {
        switchSection(5);
        if (clientPage_)
            clientPage_->connectTo(host, port, psk);
    }

    void ServerWindow::updateThemeBtnText()
    {
        if (themeBtn_)
            themeBtn_->setText(sui::isDark() ? QStringLiteral("深色 · 切到浅蓝粉") :
                                               QStringLiteral("浅蓝粉 · 切到深色"));
    }

    void ServerWindow::switchSection(int index)
    {
        if (index < 0 || index >= stack_->count())
            return;
        stack_->setCurrentIndex(index);
        for (int i = 0; i < nav_.size(); ++i)
            nav_[i]->setChecked(i == index);
    }

    void ServerWindow::refreshPairing()
    {
        if (qr_ && pskEdit_)
        {
            const int port = portSpin_ ? portSpin_->value() : 51137;
            qr_->setText(ui_detail::pairingUri(pskEdit_->text().trimmed(), port));
        }
    }

    void ServerWindow::toggleService()
    {
        if (running_)
        {
            control_->stopService();
            setRunning(false);
        }
        else
        {
            control_->startService();
            setRunning(true);
        }
    }

    void ServerWindow::setRunning(bool on)
    {
        running_ = on;
        toggle_->setText(on ? QStringLiteral("停止服务") : QStringLiteral("启动服务"));
        toggle_->setObjectName(on ? QStringLiteral("danger") : QStringLiteral("primary"));
        toggle_->style()->unpolish(toggle_);
        toggle_->style()->polish(toggle_);
    }

    void ServerWindow::appendLog(const QString &line)
    {
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));

        logLines_.append({stamp, line});
        if (logLines_.size() > ui_detail::kLogKeep)
            logLines_.remove(0, logLines_.size() - ui_detail::kLogKeep);

        log_->appendPlainText(logTime_ ? stamp + QLatin1Char(' ') + line : line);

        if (!logFile_.is_open())
            return;
        const QByteArray utf8 = line.toUtf8();
        logFile_.write(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        logFile_.write("\n");
        logFile_.flush();
    }

    void ServerWindow::refreshLogView()
    {
        QStringList out;
        out.reserve(logLines_.size());
        for (const auto &l : logLines_)
            out << (logTime_ ? l.stamp + QLatin1Char(' ') + l.text : l.text);

        log_->setPlainText(out.join(QLatin1Char('\n')));
        QScrollBar *bar = log_->verticalScrollBar();
        bar->setValue(bar->maximum());
    }

    void ServerWindow::refreshPrivacyHint()
    {
        if (!privacyRow_ || !privacySwitch_)
            return;
        if (privacySwitch_->isChecked() && connected_)
            privacyRow_->setSubtitle(QStringLiteral("已开启：屏幕背光已关闭，画面照常送出。"));
        else if (privacySwitch_->isChecked())
            privacyRow_->setSubtitle(
                QStringLiteral("已记下：客户端连上后自动关闭屏幕（当前没有连接，屏不会黑）。"));
        else
            privacyRow_->setSubtitle(
                QStringLiteral("只是背光归零，画面照常送出；停止服务或退出程序会自动点亮。"));
    }

    void ServerWindow::updateState(bool running, bool connected, const QString &client, int fps,
                                   const QString &res, const QString &codec, bool input, int port,
                                   int dropped, int overflows)
    {
        running_ = running;
        connected_ = connected;
        refreshPrivacyHint();
        if (!running)
        {
            stateLabel_->setText(QStringLiteral("未启动"));
            detailLabel_->setText(QStringLiteral("点下面的按钮开始广播，平板或 Qt 客户端即可连接"));
            chip_->setText(QStringLiteral("未启动"));
            chip_->setTone(ui::Chip::Tone::Neutral);
            if (privacySwitch_ && privacySwitch_->isChecked())
            {
                const QSignalBlocker b(privacySwitch_);
                privacySwitch_->setChecked(false);
            }
        }
        else if (connected)
        {
            stateLabel_->setText(QStringLiteral("正在投屏"));
            detailLabel_->setText(QStringLiteral("%1 · %2 · %3")
                                      .arg(client.isEmpty() ? QStringLiteral("客户端") : client,
                                           res.isEmpty() ? QStringLiteral("—") : res,
                                           codec.isEmpty() ? QStringLiteral("—") : codec));
            chip_->setText(QStringLiteral("正在投屏"));
            chip_->setTone(ui::Chip::Tone::Ok);
        }
        else
        {
            stateLabel_->setText(QStringLiteral("等待连接"));
            detailLabel_->setText(QStringLiteral("端口 %1 已就绪，等待设备接入").arg(port));
            chip_->setText(QStringLiteral("等待连接"));
            chip_->setTone(ui::Chip::Tone::Accent);
        }
        toggle_->setText(running ? QStringLiteral("停止服务") : QStringLiteral("启动服务"));
        toggle_->setObjectName(running ? QStringLiteral("danger") : QStringLiteral("primary"));
        toggle_->style()->unpolish(toggle_);
        toggle_->style()->polish(toggle_);

        tileFps_->setValue(connected ? QString::number(fps) : QStringLiteral("—"));
        tileRes_->setValue(res.isEmpty() ? QStringLiteral("—") : res);
        tileInput_->setValue(input ? QStringLiteral("已开启") : QStringLiteral("关闭"));
        tilePort_->setValue(QString::number(port));
        dFps_->setValue(connected ? QString::number(fps) : QStringLiteral("—"));
        dDrop_->setValue(connected ? QString::number(dropped) : QStringLiteral("—"));
        dOver_->setValue(connected ? QString::number(overflows) : QStringLiteral("—"));

        const QString dotColor = !running  ? QStringLiteral("#8E8E93") :
                                 connected ? QStringLiteral("#12B86B") :
                                             QStringLiteral("#3B9BFF");
        const QString dot = QStringLiteral("<span style='color:%1'>&#9679;</span>").arg(dotColor);
        status_->setText(
            QStringLiteral("%1 %2 · 端口 %3")
                .arg(dot, running ? QStringLiteral("运行中") : QStringLiteral("未启动"))
                .arg(port));

        refreshPrivacyHint();
    }

    void ServerWindow::syncConfig(const QJsonObject &config)
    {
        pendingConfig_ = config;
        if (!fpsSlider_)
            return;

        if (config.contains(QStringLiteral("fps")))
        {
            const int v = config.value(QStringLiteral("fps")).toInt();
            if (v > 0)
            {
                const QSignalBlocker block(fpsSlider_);
                fpsSlider_->setValue(v);
                fpsValue_->setText(QString::number(v));
            }
        }

        if (config.contains(QStringLiteral("quality")) && qualitySlider_)
        {
            const int v = config.value(QStringLiteral("quality")).toInt();
            if (v > 0)
            {
                const QSignalBlocker block(qualitySlider_);
                qualitySlider_->setValue(v);
                qualityValue_->setText(QString::number(v));
            }
        }

        if (config.contains(QStringLiteral("adapt_fps")) && adaptFpsSwitch_)
        {
            const QSignalBlocker block(adaptFpsSwitch_);
            adaptFpsSwitch_->setChecked(config.value(QStringLiteral("adapt_fps")).toBool());
        }

        if (config.contains(QStringLiteral("codec")) && codecSel_)
        {
            static const int codes[] = {0, 1, 2, 3, 4};
            const int codec = config.value(QStringLiteral("codec")).toInt();
            int index = 0;
            for (int i = 0; i < 5; ++i)
            {
                if (codes[i] == codec)
                {
                    index = i;
                    break;
                }
            }
            const QSignalBlocker block(codecSel_);
            codecSel_->setCurrentIndex(index);
        }

        if (config.contains(QStringLiteral("port")) && portSpin_)
        {
            const int p = config.value(QStringLiteral("port")).toInt();
            if (p >= 1024 && p <= 65535 && portSpin_->value() != p)
            {
                const QSignalBlocker block(portSpin_);
                portSpin_->setValue(p);
                refreshPairing();
            }
        }

        if (config.contains(QStringLiteral("bitrate")) && bitrate_)
        {
            static const int kbps[] = {0, 3000, 6000, 10000, 16000, 20000, 30000, 45000};
            const int v = config.value(QStringLiteral("bitrate")).toInt();
            for (int i = 0; i < 8; ++i)
            {
                if (kbps[i] == v)
                {
                    const QSignalBlocker block(bitrate_);
                    bitrate_->setCurrentIndex(i);
                    break;
                }
            }
        }

        if (config.contains(QStringLiteral("height")) && res_)
        {
            static const int heights[] = {0, 720, 1080, 1440};
            const int w = config.value(QStringLiteral("width")).toInt();
            const int h = config.value(QStringLiteral("height")).toInt();
            int index = 0;
            if (w == 0)
            {
                for (int i = 1; i < 4; ++i)
                    if (heights[i] == h)
                        index = i;
            }
            const QSignalBlocker block(res_);
            res_->setCurrentIndex(index);
        }
    }
}  // namespace tl
