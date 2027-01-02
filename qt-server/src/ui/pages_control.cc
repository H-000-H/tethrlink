#include "mainwindow.hh"

#include "core/control.hh"
#include "ui/page_helpers.hh"
#include "ui/qrcode.hh"
#include "ui/server_theme.hh"
#include "ui/server_widgets.hh"

#include <QAbstractButton>
#include <QClipboard>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTextCursor>
#include <QTimer>
#include <QVBoxLayout>

namespace tl
{
    namespace
    {
        constexpr int kSectionGap = 20;
    }

    void ServerWindow::buildInputPage()
    {
        auto *content = new QWidget;
        auto *v = new QVBoxLayout(content);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(kSectionGap);

        v->addWidget(ui_detail::pageHeader(
            QStringLiteral("输入与权限"), QStringLiteral("谁可以通过投屏操作这台电脑")));

        auto *perm = new ui::Group(
            QStringLiteral("权限"),
            QStringLiteral("只在可信网络下允许控制；公共 WiFi 建议先到「配对」页换一次密钥。"));
        touchSwitch_ = new ui::Switch;
        perm->addRow(new ui::ActionRow(QStringLiteral("允许客户端控制指针与键盘"),
                                       QStringLiteral("关闭时只推视频流，不接收任何输入事件。"),
                                       touchSwitch_));
        v->addWidget(perm);

        auto *perf = new ui::Group(QStringLiteral("性能"),
                                   QStringLiteral("降帧会牺牲顺滑度来换更低延迟，默认关闭。"));
        adaptFpsSwitch_ = new ui::Switch;
        perf->addRow(new ui::ActionRow(QStringLiteral("延迟高时自动降帧"),
                                       QStringLiteral("码率降到最低仍卡顿时逐步降帧，下次连接生效。"),
                                       adaptFpsSwitch_));
        v->addWidget(perf);

        auto *privacy = new ui::Group(
            QStringLiteral("显示"), QStringLiteral("投屏期间让本机屏幕黑掉，外人看不到你在操作什么。"));
        privacySwitch_ = new ui::Switch;
        privacyRow_ = new ui::ActionRow(
            QStringLiteral("关闭屏幕显示（私密模式）"),
            QStringLiteral("只是背光归零，画面照常送出；停止服务或退出程序会自动点亮。"),
            privacySwitch_);
        privacy->addRow(privacyRow_);
#ifdef Q_OS_WIN
        auto *screenOff = new QPushButton(QStringLiteral("关闭内屏"), privacy);
        screenOff->setObjectName(QStringLiteral("ghost"));
        screenOff->setCursor(Qt::PointingHandCursor);
        screenOff->setToolTip(
            QStringLiteral("只把内屏背光压到 0，不进入睡眠；平板连接时自动点亮，也可用恢复屏幕快捷方式。"));
        privacy->addRow(new ui::ActionRow(
            QStringLiteral("关闭内屏（保持在线）"),
            QStringLiteral("只压背光到 0，不触发 Modern Standby；平板连接时自动点亮，恢复屏幕快捷方式也能点亮。"),
            screenOff));
        connect(screenOff, &QPushButton::clicked, this, [this] {
            const QString bin = Control::backendPath();
            if (bin.isEmpty())
            {
                appendLog(QStringLiteral("关闭显示器失败：未找到 tethrlink-core"));
                return;
            }
            QProcess proc;
            proc.setProgram(bin);
            proc.setArguments({QStringLiteral("--screen-off")});
            proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
                args->flags |= 0x08000000; // CREATE_NO_WINDOW
            });
            if (!proc.startDetached())
            {
                appendLog(QStringLiteral("关闭显示器失败：无法启动 %1").arg(bin));
                return;
            }
            appendLog(QStringLiteral("已关闭内屏背光；系统保持在线，投屏连接时自动点亮"));
        });
#endif
        v->addWidget(privacy);

        auto *session = new ui::Group(QStringLiteral("会话"),
                                      QStringLiteral("需要立刻收回控制权时用这个：客户端会被直接踢下线。"));
        auto *stopAll = new QPushButton(QStringLiteral("断开并停止投屏"));
        stopAll->setObjectName(QStringLiteral("quietDanger"));
        stopAll->setCursor(Qt::PointingHandCursor);
        connect(stopAll, &QPushButton::clicked, this, [this] {
            if (running_)
            {
                control_->stopService();
                setRunning(false);
            }
        });
        session->addRow(new ui::ActionRow(QStringLiteral("断开所有客户端"),
                                          QStringLiteral("已配对的密钥不受影响。"), stopAll));
        v->addWidget(session);
        v->addStretch(1);

        connect(touchSwitch_, &ui::Switch::toggled, this,
                [this](bool on) { control_->apply({{"touch_enabled", on}}); });
        connect(adaptFpsSwitch_, &ui::Switch::toggled, this,
                [this](bool on) { control_->apply({{"adapt_fps", on}}); });
        connect(privacySwitch_, &ui::Switch::toggled, this, [this](bool on) {
            control_->apply({{"privacy_mode", on}});
            refreshPrivacyHint();
        });
        stack_->addWidget(ui_detail::scrollWrap(content));
    }

    void ServerWindow::buildPairingPage()
    {
        auto *content = new QWidget;
        auto *v = new QVBoxLayout(content);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(kSectionGap);

        v->addWidget(ui_detail::pageHeader(
            QStringLiteral("配对与网络"), QStringLiteral("端口与预共享密钥，客户端必须与之一致")));

        auto *scan = new ui::Group(
            QStringLiteral("扫码配对"),
            QStringLiteral("打开 Android 客户端 →「扫描电脑上的配对二维码」，密钥与地址会直接写入设备注册表。"));
        auto *scanBox = new QWidget;
        scanBox->setAttribute(Qt::WA_StyledBackground, false);
        auto *sh = new QHBoxLayout(scanBox);
        sh->setContentsMargins(16, 14, 16, 16);
        sh->setSpacing(18);

        qr_ = new ui::QrCode(188);
        sh->addWidget(qr_, 0, Qt::AlignTop);

        auto *info = new QVBoxLayout;
        info->setContentsMargins(0, 2, 0, 0);
        info->setSpacing(6);

        auto *scanTitle = new QLabel(QStringLiteral("用平板扫这个码"));
        scanTitle->setObjectName(QStringLiteral("h2"));
        auto *scanDesc = ui_detail::muted(
            QStringLiteral("二维码包含主机名、首选 IP、端口和密钥，扫到即完成配对。"));

        auto *copyUri = new QPushButton(QStringLiteral("复制配对链接"));
        copyUri->setObjectName(QStringLiteral("ghost"));
        copyUri->setCursor(Qt::PointingHandCursor);
        connect(copyUri, &QPushButton::clicked, this, [this, copyUri] {
#ifdef _WIN32
            const int defaultPort = 8765;
#else
            const int defaultPort = 51137;
#endif
            const int port = portSpin_ ? portSpin_->value() : defaultPort;
            QGuiApplication::clipboard()->setText(
                ui_detail::pairingUri(pskEdit_->text().trimmed(), port));
            copyUri->setText(QStringLiteral("已复制 ✓"));
            QTimer::singleShot(1500, copyUri,
                               [copyUri] { copyUri->setText(QStringLiteral("复制配对链接")); });
        });

        auto *copyRow = new QHBoxLayout;
        copyRow->setContentsMargins(0, 0, 0, 0);
        copyRow->addWidget(copyUri);
        copyRow->addStretch(1);

        info->addWidget(scanTitle);
        info->addWidget(scanDesc);
        info->addStretch(1);
        info->addLayout(copyRow);

        sh->addLayout(info, 1);
        scan->addWidget(scanBox);
        v->addWidget(scan);

        auto *net = new ui::Group(QStringLiteral("网络"),
                                  QStringLiteral("剪贴板、音频与测速使用相邻端口，防火墙需要一起放行。"));
        portSpin_ = new QSpinBox;
        portSpin_->setRange(1024, 65535);
#ifdef _WIN32
        portSpin_->setValue(8765);
#else
        portSpin_->setValue(51137);
#endif
        portSpin_->setFixedWidth(112);
        net->addRow(new ui::ActionRow(QStringLiteral("监听端口"),
                                      QStringLiteral("剪贴板 +2，音频 +3，测速 +1"), portSpin_));
        v->addWidget(net);

        auto *keys = new ui::Group(
            QStringLiteral("预共享密钥"),
            QStringLiteral("换设备或换网络后建议重新生成一次：旧密钥不会失效，只能靠换掉它来踢人。"));
        auto *keyBox = new QWidget;
        keyBox->setAttribute(Qt::WA_StyledBackground, false);
        auto *kv = new QVBoxLayout(keyBox);
        kv->setContentsMargins(16, 12, 16, 14);
        kv->setSpacing(10);

        pskEdit_ = new QLineEdit;
        pskEdit_->setObjectName(QStringLiteral("psk"));
        pskEdit_->setReadOnly(true);
        kv->addWidget(pskEdit_);

        auto *rowBtns = new QHBoxLayout;
        rowBtns->setContentsMargins(0, 0, 0, 0);
        rowBtns->setSpacing(8);

        auto *gen = new QPushButton(QStringLiteral("重新生成"));
        gen->setObjectName(QStringLiteral("ghost"));
        gen->setCursor(Qt::PointingHandCursor);
        auto *copy = new QPushButton(QStringLiteral("复制"));
        copy->setObjectName(QStringLiteral("ghost"));
        copy->setCursor(Qt::PointingHandCursor);
        connect(gen, &QPushButton::clicked, this, [this] { control_->generatePsk(); });
        connect(copy, &QPushButton::clicked, this, [this, copy] {
            QGuiApplication::clipboard()->setText(pskEdit_->text().trimmed());
            copy->setText(QStringLiteral("已复制 ✓"));
            QTimer::singleShot(1500, copy, [copy] { copy->setText(QStringLiteral("复制")); });
        });

        auto *hint = new QLabel(QStringLiteral("保存在本机配置目录，重启保持不变"), keyBox);
        hint->setObjectName(QStringLiteral("caption"));
        rowBtns->addWidget(gen);
        rowBtns->addWidget(copy);
        rowBtns->addStretch(1);
        rowBtns->addWidget(hint, 0, Qt::AlignVCenter);
        kv->addLayout(rowBtns);
        keys->addWidget(keyBox);
        v->addWidget(keys);
        v->addStretch(1);

        connect(portSpin_, &QSpinBox::valueChanged, this, [this](int val) {
            control_->apply({{"port", val}});
            refreshPairing();
        });
        stack_->addWidget(ui_detail::scrollWrap(content));
    }

    void ServerWindow::buildDiagPage()
    {
        auto *content = new QWidget;
        auto *v = new QVBoxLayout(content);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(kSectionGap);

        v->addWidget(ui_detail::pageHeader(
            QStringLiteral("诊断"), QStringLiteral("实时指标与运行日志")));

        auto *tiles = new QWidget;
        auto *th = new QHBoxLayout(tiles);
        th->setContentsMargins(0, 0, 0, 0);
        th->setSpacing(10);
        dFps_ = new ui::StatTile(QStringLiteral("编码帧率"), QStringLiteral("fps"));
        dDrop_ = new ui::StatTile(QStringLiteral("丢帧"), QStringLiteral("帧/秒"));
        dOver_ = new ui::StatTile(QStringLiteral("溢出"), QStringLiteral("次/秒"));
        for (auto *t : {dFps_, dDrop_, dOver_})
            th->addWidget(t, 1);
        v->addWidget(tiles);

        auto *logGroup = new ui::Group(
            QStringLiteral("运行日志"),
            QStringLiteral("丢帧与溢出是每秒增量，不是累计值。日志同时写入 gui.log（单文件上限 4 MB）。"));
        auto *toolsHost = new QWidget;
        auto *tools = new QHBoxLayout(toolsHost);
        tools->setContentsMargins(0, 0, 0, 0);
        tools->setSpacing(4);
        auto *copyLog = new QPushButton(QStringLiteral("复制"));
        copyLog->setObjectName(QStringLiteral("quiet"));
        copyLog->setCursor(Qt::PointingHandCursor);
        auto *clearLog = new QPushButton(QStringLiteral("清空"));
        clearLog->setObjectName(QStringLiteral("quiet"));
        clearLog->setCursor(Qt::PointingHandCursor);
        tools->addWidget(copyLog);
        tools->addWidget(clearLog);
        logGroup->setHeaderSuffix(toolsHost);

        auto *logBox = new QWidget;
        logBox->setAttribute(Qt::WA_StyledBackground, false);
        auto *lv = new QVBoxLayout(logBox);
        lv->setContentsMargins(16, 6, 16, 16);
        lv->setSpacing(10);

        auto *timeRow = new QHBoxLayout;
        timeRow->setContentsMargins(0, 0, 0, 0);
        auto *timeLabel = new QLabel(QStringLiteral("显示时间"), logBox);
        timeLabel->setObjectName(QStringLiteral("h3"));
        timeRow->addWidget(timeLabel);
        timeRow->addStretch(1);

        logTimeSwitch_ = new ui::Switch;
        logTimeSwitch_->setChecked(logTime_);
        timeRow->addWidget(logTimeSwitch_);
        lv->addLayout(timeRow);

        log_ = new QPlainTextEdit;
        log_->setObjectName(QStringLiteral("log"));
        log_->setReadOnly(true);
        log_->setMaximumBlockCount(ui_detail::kLogKeep);
        log_->setMinimumHeight(300);
        lv->addWidget(log_, 1);

        logGroup->addWidget(logBox);
        v->addWidget(logGroup, 1);

        connect(logTimeSwitch_, &QAbstractButton::toggled, this, [this](bool on) {
            logTime_ = on;
            QSettings pref(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
            pref.setValue(QStringLiteral("log/showTime"), on);
            refreshLogView();
        });
        connect(copyLog, &QPushButton::clicked, this, [this] {
            log_->selectAll();
            log_->copy();
            QTextCursor cur = log_->textCursor();
            cur.clearSelection();
            log_->setTextCursor(cur);
        });
        connect(clearLog, &QPushButton::clicked, this, [this] {
            log_->clear();
            logLines_.clear();
        });

        stack_->addWidget(ui_detail::scrollWrap(content));
    }

}  // namespace tl
