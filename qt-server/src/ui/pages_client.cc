#include "ui/pages_client.hh"

#include "ui/page_helpers.hh"
#include "ui/server_theme.hh"
#include "ui/server_widgets.hh"
#include "ui/streamview.hh"

#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QNetworkInterface>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardPaths>
#include <QStyle>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <algorithm>

namespace tl
{
    namespace
    {
        constexpr int kSectionGap = 20;
        constexpr int kFpsChoices[] = {30, 60, 90, 120};
        constexpr int kBitrateChoices[] = {0, 8000, 12000, 16000, 24000};
    }  // namespace

    ClientWorkspace::ClientWorkspace(QWidget *parent) : QWidget(parent)
    {
        buildUi();
        loadSettings();
        refreshLinkInfo();

        connect(&session_, &Session::stateChanged, this,
                [this](Session::State s, const QString &detail) {
                    switch (s)
                    {
                    case Session::State::Streaming: setPhase(Phase::Streaming, detail); break;
                    case Session::State::Error: setPhase(Phase::Failed, detail); break;
                    case Session::State::Idle: setPhase(Phase::Idle, detail); break;
                    default: setPhase(Phase::Connecting, detail); break;
                    }
                });

        connect(&session_, &Session::frameReady, this,
                [this](const QByteArray &payload, int codec) {
                    if (!decoder_ || decoderCodec_ != codec)
                    {
                        delete decoder_;
                        decoder_ = new Decoder;
                        decoder_->open(codec);
                        decoderCodec_ = codec;
                    }
                    const QImage img = decoder_->decode(payload);
                    if (img.isNull())
                        return;
                    const bool firstFrame = lastFrame_.isNull();
                    lastFrame_ = img;
                    if (firstFrame)
                    {
                        emit logLine(QStringLiteral("[客户端] 首帧解码成功：%1×%2")
                                         .arg(img.width())
                                         .arg(img.height()));
                    }
                    if (viewerView_)
                        viewerView_->setImage(img);
                });

        connect(&session_, &Session::statsUpdated, this, [this](const StreamStats &st) {
            if (tileFps_)
                tileFps_->setValue(QString::number(st.fps));
            if (tileMbps_)
                tileMbps_->setValue(QString::number(double(st.mbps), 'f', 1));
            if (tileSrc_)
                tileSrc_->setValue(QString::number(st.srcFps));
            if (tileDrop_)
                tileDrop_->setValue(QString::number(st.drop));
            if (viewerStatus_)
            {
                const QString perm = !hostInputAllowed_            ? QStringLiteral("服务端仅观看") :
                                     !allowControlSw_->isChecked() ? QStringLiteral("本地仅观看") :
                                                                     QStringLiteral("控制中");
                viewerStatus_->setText(QStringLiteral("%1 FPS · %2 Mbps · %3")
                                           .arg(st.fps)
                                           .arg(double(st.mbps), 0, 'f', 1)
                                           .arg(perm));
            }
        });

        connect(&session_, &Session::privacyChanged, this, [this](bool on) {
            if (privacySw_)
            {
                const QSignalBlocker b(privacySw_);
                privacySw_->setChecked(on);
            }
            if (viewerPrivacyBtn_)
                viewerPrivacyBtn_->setText(on ? QStringLiteral("隐私:开") : QStringLiteral("隐私:关"));
        });

        connect(&session_, &Session::inputAllowedChanged, this, [this](bool allowed) {
            hostInputAllowed_ = allowed;
            syncControlUi();
        });

        connect(&session_, &Session::logLine, this, &ClientWorkspace::logLine);
    }

    ClientWorkspace::~ClientWorkspace()
    {
        // 先断开 session 信号再停连接，避免析构期回调 setPhase/logLine 访问已释放控件引发崩溃。
        session_.disconnect(this);
        if (reconnectTimer_)
            reconnectTimer_->stop();
        closeViewer();
        session_.stop();
        delete decoder_;
        decoder_ = nullptr;
    }

    void ClientWorkspace::buildUi()
    {
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);

        auto *content = new QWidget;
        auto *v = new QVBoxLayout(content);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(kSectionGap);

        v->addWidget(ui_detail::pageHeader(
            QStringLiteral("远控电脑"),
            QStringLiteral("直接连接另一台运行 TethrLink 的 Linux / Windows 主机并操作其屏幕")));

        // ── 顶部连接状态卡 ───────────────────────────────────────────────────
        auto *hero = new QFrame;
        hero->setObjectName(QStringLiteral("heroBox"));
        hero->setAttribute(Qt::WA_StyledBackground, true);
        auto *hv = new QVBoxLayout(hero);
        hv->setContentsMargins(20, 20, 20, 20);
        hv->setSpacing(0);

        auto *titleRow = new QHBoxLayout;
        titleRow->setContentsMargins(0, 0, 0, 0);
        titleRow->setSpacing(10);
        stateLabel_ = new QLabel(QStringLiteral("未连接"), hero);
        stateLabel_->setObjectName(QStringLiteral("heroTitle"));
        chip_ = new ui::Chip(QStringLiteral("空闲"), ui::Chip::Tone::Neutral, hero);
        titleRow->addWidget(stateLabel_, 1);
        titleRow->addWidget(chip_, 0, Qt::AlignVCenter);
        hv->addLayout(titleRow);

        auto *detailMargin = new QHBoxLayout;
        detailMargin->setContentsMargins(0, 7, 0, 0);
        detailLabel_ = new QLabel(
            QStringLiteral("填写目标主机 IP 与配对密钥，或点「粘贴配对链接」一键填入"), hero);
        detailLabel_->setObjectName(QStringLiteral("heroDetail"));
        detailLabel_->setWordWrap(true);
        detailMargin->addWidget(detailLabel_);
        hv->addLayout(detailMargin);

        connectBtn_ = new QPushButton(QStringLiteral("连接主机"), hero);
        connectBtn_->setObjectName(QStringLiteral("primary"));
        connectBtn_->setCursor(Qt::PointingHandCursor);
        connect(connectBtn_, &QPushButton::clicked, this, [this] {
            if (phase_ == Phase::Streaming || phase_ == Phase::Connecting)
                stopSession();
            else
                startSession();
        });

        openViewerBtn_ = new QPushButton(QStringLiteral("打开投屏窗口"), hero);
        openViewerBtn_->setObjectName(QStringLiteral("ghost"));
        openViewerBtn_->setCursor(Qt::PointingHandCursor);
        openViewerBtn_->setEnabled(false);
        connect(openViewerBtn_, &QPushButton::clicked, this, &ClientWorkspace::ensureViewer);

        auto *pasteBtn = new QPushButton(QStringLiteral("粘贴配对链接"), hero);
        pasteBtn->setObjectName(QStringLiteral("ghost"));
        pasteBtn->setCursor(Qt::PointingHandCursor);
        connect(pasteBtn, &QPushButton::clicked, this, &ClientWorkspace::pastePairingUri);

        discoverBtn_ = new QPushButton(QStringLiteral("局域网发现"), hero);
        discoverBtn_->setObjectName(QStringLiteral("quiet"));
        discoverBtn_->setCursor(Qt::PointingHandCursor);
        connect(discoverBtn_, &QPushButton::clicked, this, &ClientWorkspace::startDiscovery);

        scanBtn_ = new QPushButton(QStringLiteral("扫描网段"), hero);
        scanBtn_->setObjectName(QStringLiteral("quiet"));
        scanBtn_->setCursor(Qt::PointingHandCursor);
        connect(scanBtn_, &QPushButton::clicked, this, &ClientWorkspace::startSubnetScan);

        auto *actions = new QHBoxLayout;
        actions->setContentsMargins(0, 16, 0, 0);
        actions->setSpacing(8);
        actions->addWidget(connectBtn_);
        actions->addWidget(openViewerBtn_);
        actions->addWidget(pasteBtn);
        actions->addWidget(discoverBtn_);
        actions->addWidget(scanBtn_);
        actions->addStretch(1);
        hv->addLayout(actions);
        v->addWidget(hero);

        // ── 实时指标行 ───────────────────────────────────────────────────────
        auto *tiles = new QWidget;
        auto *th = new QHBoxLayout(tiles);
        th->setContentsMargins(0, 0, 0, 0);
        th->setSpacing(10);
        tileFps_ = new ui::StatTile(QStringLiteral("帧率"), QStringLiteral("fps"));
        tileMbps_ = new ui::StatTile(QStringLiteral("码率"), QStringLiteral("Mbps"));
        tileSrc_ = new ui::StatTile(QStringLiteral("源帧率"), QStringLiteral("fps"));
        tileDrop_ = new ui::StatTile(QStringLiteral("丢帧"));
        for (auto *t : {tileFps_, tileMbps_, tileSrc_, tileDrop_})
            th->addWidget(t, 1);
        v->addWidget(tiles);

        // ── 目标主机连接参数 ─────────────────────────────────────────────────
        auto *targetGrp = new ui::Group(
            QStringLiteral("目标主机"),
            QStringLiteral(
                "支持局域网、USB 共享、SSH 转发及 EasyTier / Tailscale 等任意虚拟组网 IP。"));
        hostEdit_ = new QLineEdit(targetGrp);
        hostEdit_->setPlaceholderText(QStringLiteral("如 192.168.1.10 或 100.x.x.x"));
        hostEdit_->setMinimumWidth(260);
        connect(hostEdit_, &QLineEdit::textChanged, this, [this] {
            refreshLinkInfo();
            saveSettings();
        });
        connect(hostEdit_, &QLineEdit::returnPressed, this, &ClientWorkspace::startSession);
        targetGrp->addRow(new ui::ActionRow(
            QStringLiteral("主机地址"), QStringLiteral("可直接填 IP，留空可先点上方局域网发现。"),
            hostEdit_));

        portSpin_ = new QSpinBox(targetGrp);
        portSpin_->setRange(1024, 65535);
        portSpin_->setValue(51137);
        connect(portSpin_, qOverload<int>(&QSpinBox::valueChanged), this,
                [this] { saveSettings(); });
        targetGrp->addRow(new ui::ActionRow(
            QStringLiteral("端口"),
            QStringLiteral("Linux 默认 51137，Windows 默认 8765 或 51137。"), portSpin_));

        pskEdit_ = new QLineEdit(targetGrp);
        pskEdit_->setPlaceholderText(QStringLiteral("粘贴对方「配对」页的预共享密钥"));
        pskEdit_->setMinimumWidth(260);
        connect(pskEdit_, &QLineEdit::textChanged, this, [this] { saveSettings(); });
        targetGrp->addRow(new ui::ActionRow(QStringLiteral("配对密钥（PSK）"),
                                            QStringLiteral("必须与目标主机配对页的密钥一致。"),
                                            pskEdit_));

        linkInfo_ = ui_detail::muted(QStringLiteral("本机链路检测中…"));
        auto *linkWrap = new QWidget(targetGrp);
        auto *ll = new QHBoxLayout(linkWrap);
        ll->setContentsMargins(16, 10, 16, 12);
        ll->addWidget(linkInfo_);
        targetGrp->addWidget(linkWrap);
        v->addWidget(targetGrp);

        // ── 会话控制（键鼠、剪贴板、隐私、快捷键、电源）────────────────────────
        auto *ctrlGrp = new ui::Group(
            QStringLiteral("会话控制"),
            QStringLiteral("连接成功后可随时切换隐私屏、声音路由，或发送系统组合键。"));

        allowControlSw_ = new ui::Switch(ctrlGrp);
        allowControlSw_->setChecked(true);
        connect(allowControlSw_, &QAbstractButton::toggled, this, [this](bool on) {
            saveSettings();
            syncControlUi();
            if (phase_ == Phase::Streaming)
            {
                emit logLine(on ? QStringLiteral("[客户端] 已开启远端键鼠控制") :
                                  QStringLiteral("[客户端] 已切换为仅观看模式，不再发送输入"));
            }
        });
        ctrlGrp->addRow(new ui::ActionRow(QStringLiteral("允许控制远端键鼠"),
                                          QStringLiteral("关闭后仅观看画面，不向对方注入输入（实时生效）。"),
                                          allowControlSw_));

        clipboardSw_ = new ui::Switch(ctrlGrp);
        clipboardSw_->setChecked(true);
        connect(clipboardSw_, &QAbstractButton::toggled, this, [this] { saveSettings(); });
        ctrlGrp->addRow(new ui::ActionRow(QStringLiteral("双向剪贴板同步"),
                                          QStringLiteral("复制纯文本时在两台电脑之间自动同步。"),
                                          clipboardSw_));

        privacySw_ = new ui::Switch(ctrlGrp);
        privacySw_->setChecked(false);
        connect(privacySw_, &QAbstractButton::toggled, this, [this](bool on) {
            if (phase_ != Phase::Streaming)
                return;
            if (!canControl())
            {
                const QSignalBlocker b(privacySw_);
                privacySw_->setChecked(!on);
                emit logLine(QStringLiteral("[客户端] 当前为仅观看模式，无法切换远端隐私屏"));
                return;
            }
            session_.setPrivacy(on);
        });
        ctrlGrp->addRow(new ui::ActionRow(
            QStringLiteral("远端隐私屏"),
            QStringLiteral("熄灭对方物理显示器，仅保留远程投屏与操控。"), privacySw_));

        audioRouteSel_ = new ui::SelectBox(ctrlGrp);
        audioRouteSel_->addItems({QStringLiteral("仅本机有声"), QStringLiteral("两边都有声")});
        connect(audioRouteSel_, &ui::SelectBox::currentIndexChanged, this, [this](int idx) {
            saveSettings();
            if (viewerAudioBtn_)
                viewerAudioBtn_->setText(idx == 0 ? QStringLiteral("声音:本机") :
                                                    QStringLiteral("声音:两边"));
            if (phase_ == Phase::Streaming)
                session_.setAudioRoute(idx == 0 ? 1 : 0);
        });
        ctrlGrp->addRow(new ui::ActionRow(QStringLiteral("声音输出"),
                                          QStringLiteral("决定远端音频是否同时在对方扬声器播放。"),
                                          audioRouteSel_));

        // 远端快捷组合键 + SAS + 截图 + 刷新关键帧
        auto *keyRow = new QWidget(ctrlGrp);
        auto *kl = new QHBoxLayout(keyRow);
        kl->setContentsMargins(16, 12, 16, 12);
        kl->setSpacing(8);
        auto addCombo = [&](const QString &text, const QList<uint8_t> &keys) {
            auto *b = new QPushButton(text, keyRow);
            b->setObjectName(QStringLiteral("ghost"));
            b->setCursor(Qt::PointingHandCursor);
            connect(b, &QPushButton::clicked, this, [this, keys, text] {
                if (phase_ != Phase::Streaming || !canControl())
                    return;
                session_.tapKeys(keys);
                emit logLine(QStringLiteral("[客户端] 已发送远端快捷键：%1").arg(text));
            });
            kl->addWidget(b);
        };
        auto *sasBtn = new QPushButton(QStringLiteral("Ctrl+Alt+Del"), keyRow);
        sasBtn->setObjectName(QStringLiteral("ghost"));
        sasBtn->setCursor(Qt::PointingHandCursor);
        connect(sasBtn, &QPushButton::clicked, this, [this] {
            if (phase_ != Phase::Streaming || !canControl())
                return;
            session_.requestPower(5);
            emit logLine(QStringLiteral("[客户端] 已发送安全组合键：Ctrl+Alt+Del"));
        });
        kl->addWidget(sasBtn);
        addCombo(QStringLiteral("任务管理器"), {0xE0, 0xE1, 0x29});
        addCombo(QStringLiteral("Alt+Tab"), {0xE2, 0x2B});
        addCombo(QStringLiteral("Win+D"), {0xE3, 0x07});
        addCombo(QStringLiteral("Alt+F4"), {0xE2, 0x3D});

        auto *shotBtn = new QPushButton(QStringLiteral("截图"), keyRow);
        shotBtn->setObjectName(QStringLiteral("quiet"));
        shotBtn->setCursor(Qt::PointingHandCursor);
        connect(shotBtn, &QPushButton::clicked, this, [this] { saveScreenshot(); });
        kl->addWidget(shotBtn);

        auto *kfBtn = new QPushButton(QStringLiteral("刷新画面"), keyRow);
        kfBtn->setObjectName(QStringLiteral("quiet"));
        kfBtn->setCursor(Qt::PointingHandCursor);
        connect(kfBtn, &QPushButton::clicked, this, [this] {
            if (phase_ == Phase::Streaming)
                session_.requestKeyframe();
        });
        kl->addWidget(kfBtn);
        kl->addStretch(1);
        ctrlGrp->addRow(keyRow);

        // 远端电源与系统控制（锁屏 / 睡眠 / 重启 / 关机）
        auto *pwrBox = new QWidget(ctrlGrp);
        auto *pl = new QHBoxLayout(pwrBox);
        pl->setContentsMargins(0, 0, 0, 0);
        pl->setSpacing(8);
        auto *lockBtn = new QPushButton(QStringLiteral("锁屏"), pwrBox);
        lockBtn->setObjectName(QStringLiteral("ghost"));
        lockBtn->setCursor(Qt::PointingHandCursor);
        connect(lockBtn, &QPushButton::clicked, this, [this] {
            if (phase_ != Phase::Streaming || !canControl())
                return;
            session_.requestPower(3);
            emit logLine(QStringLiteral("[客户端] 已请求锁定远端屏幕"));
        });
        auto *sleepBtn = new QPushButton(QStringLiteral("睡眠"), pwrBox);
        sleepBtn->setObjectName(QStringLiteral("ghost"));
        sleepBtn->setCursor(Qt::PointingHandCursor);
        connect(sleepBtn, &QPushButton::clicked, this, [this] {
            if (phase_ != Phase::Streaming || !canControl())
                return;
            if (QMessageBox::question(this, QStringLiteral("让远端主机睡眠"),
                                      QStringLiteral("确定让目标电脑进入睡眠？投屏将断开。"))
                == QMessageBox::Yes)
                session_.requestPower(4);
        });
        auto *rebootBtn = new QPushButton(QStringLiteral("重启对方"), pwrBox);
        rebootBtn->setObjectName(QStringLiteral("quietDanger"));
        rebootBtn->setCursor(Qt::PointingHandCursor);
        connect(rebootBtn, &QPushButton::clicked, this, [this] {
            if (phase_ != Phase::Streaming || !canControl())
                return;
            if (QMessageBox::question(this, QStringLiteral("重启远端主机"),
                                      QStringLiteral("确定重启目标电脑？投屏会立即断开。"))
                == QMessageBox::Yes)
                session_.requestPower(1);
        });
        auto *offBtn = new QPushButton(QStringLiteral("关机"), pwrBox);
        offBtn->setObjectName(QStringLiteral("quietDanger"));
        offBtn->setCursor(Qt::PointingHandCursor);
        connect(offBtn, &QPushButton::clicked, this, [this] {
            if (phase_ != Phase::Streaming || !canControl())
                return;
            if (QMessageBox::question(this, QStringLiteral("关闭远端主机"),
                                      QStringLiteral("确定让目标电脑关机？"))
                == QMessageBox::Yes)
                session_.requestPower(2);
        });
        pl->addWidget(lockBtn);
        pl->addWidget(sleepBtn);
        pl->addWidget(rebootBtn);
        pl->addWidget(offBtn);
        ctrlGrp->addRow(new ui::ActionRow(QStringLiteral("远端系统与电源"),
                                          QStringLiteral("需本机与目标主机均允许控制。"), pwrBox));
        v->addWidget(ctrlGrp);

        // ── 画面与传输偏好 ───────────────────────────────────────────────────
        auto *vidGrp = new ui::Group(QStringLiteral("画面与传输"),
                                     QStringLiteral("修改后将在下次连接生效；缩放方式实时生效。"));

        transportSel_ = new ui::SelectBox(vidGrp);
        transportSel_->addItems(
            {QStringLiteral("UDP 优先"), QStringLiteral("仅 TCP"), QStringLiteral("仅 UDP")});
        connect(transportSel_, &ui::SelectBox::currentIndexChanged, this,
                [this] { saveSettings(); });
        vidGrp->addRow(new ui::ActionRow(
            QStringLiteral("传输方式"),
            QStringLiteral("默认 UDP 优先（RUDP），打不通自动回落 TCP。"), transportSel_));

        mirrorSel_ = new ui::SelectBox(vidGrp);
        mirrorSel_->addItems({QStringLiteral("扩展屏"), QStringLiteral("镜像主屏")});
        connect(mirrorSel_, &ui::SelectBox::currentIndexChanged, this, [this] { saveSettings(); });
        vidGrp->addRow(new ui::ActionRow(
            QStringLiteral("显示模式"),
            QStringLiteral("扩展会请求新建虚拟屏；镜像复制对方当前桌面。"), mirrorSel_));

        codecSel_ = new ui::SelectBox(vidGrp);
        codecSel_->addItems({QStringLiteral("自动"), QStringLiteral("H.264"),
                             QStringLiteral("H.265"), QStringLiteral("AV1"),
                             QStringLiteral("JPEG")});
        connect(codecSel_, &ui::SelectBox::currentIndexChanged, this, [this] { saveSettings(); });
        vidGrp->addRow(new ui::ActionRow(QStringLiteral("编码偏好"), QString(), codecSel_));

        scalingSel_ = new ui::SelectBox(vidGrp);
        scalingSel_->addItems({QStringLiteral("等比留边"), QStringLiteral("等比裁切"),
                               QStringLiteral("拉伸铺满"), QStringLiteral("按宽适配")});
        connect(scalingSel_, &ui::SelectBox::currentIndexChanged, this, [this](int idx) {
            saveSettings();
            if (viewerView_)
                viewerView_->applyScalingIndex(idx);
        });
        vidGrp->addRow(new ui::ActionRow(QStringLiteral("窗口缩放"), QString(), scalingSel_));

        fpsSel_ = new ui::SelectBox(vidGrp);
        fpsSel_->addItems({QStringLiteral("30 fps"), QStringLiteral("60 fps"),
                           QStringLiteral("90 fps"), QStringLiteral("120 fps")});
        fpsSel_->setCurrentIndex(1);
        connect(fpsSel_, &ui::SelectBox::currentIndexChanged, this, [this] { saveSettings(); });
        vidGrp->addRow(new ui::ActionRow(QStringLiteral("请求帧率"), QString(), fpsSel_));

        bitrateSel_ = new ui::SelectBox(vidGrp);
        bitrateSel_->addItems({QStringLiteral("自动"), QStringLiteral("8 Mbps"),
                               QStringLiteral("12 Mbps"), QStringLiteral("16 Mbps"),
                               QStringLiteral("24 Mbps")});
        connect(bitrateSel_, &ui::SelectBox::currentIndexChanged, this, [this] { saveSettings(); });
        vidGrp->addRow(new ui::ActionRow(QStringLiteral("目标码率"), QString(), bitrateSel_));

        auto *speedBtn = new QPushButton(QStringLiteral("链路测速"), vidGrp);
        speedBtn->setObjectName(QStringLiteral("ghost"));
        speedBtn->setCursor(Qt::PointingHandCursor);
        connect(speedBtn, &QPushButton::clicked, this, &ClientWorkspace::runSpeedTest);
        auto *speedRow =
            new ui::ActionRow(QStringLiteral("链路测速"),
                              QStringLiteral("测试到目标主机端口 +1 的实际吞吐。"), speedBtn);
        vidGrp->addRow(speedRow);

        speedLabel_ = ui_detail::muted(QString());
        speedLabel_->setVisible(false);
        auto *spWrap = new QWidget(vidGrp);
        auto *sl = new QHBoxLayout(spWrap);
        sl->setContentsMargins(16, 4, 16, 10);
        sl->addWidget(speedLabel_);
        vidGrp->addWidget(spWrap);

        autoReconnectSw_ = new ui::Switch(vidGrp);
        autoReconnectSw_->setChecked(true);
        connect(autoReconnectSw_, &QAbstractButton::toggled, this, [this] { saveSettings(); });
        vidGrp->addRow(new ui::ActionRow(
            QStringLiteral("断线自动重连"),
            QStringLiteral("网络短暂波动时按 1/2/4/8 秒退避自动重连。"), autoReconnectSw_));
        v->addWidget(vidGrp);
        v->addStretch(1);

        outer->addWidget(ui_detail::scrollWrap(content));
    }

    void ClientWorkspace::loadSettings()
    {
        QSettings s(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
        s.beginGroup(QStringLiteral("client"));
        {
            const QSignalBlocker b1(hostEdit_);
            const QSignalBlocker b2(portSpin_);
            const QSignalBlocker b3(pskEdit_);
            hostEdit_->setText(s.value(QStringLiteral("host")).toString());
            portSpin_->setValue(s.value(QStringLiteral("port"), 51137).toInt());
            pskEdit_->setText(s.value(QStringLiteral("psk")).toString());
        }
        {
            const QSignalBlocker b(allowControlSw_);
            allowControlSw_->setChecked(s.value(QStringLiteral("allowControl"), true).toBool());
        }
        {
            const QSignalBlocker b(clipboardSw_);
            clipboardSw_->setChecked(s.value(QStringLiteral("clipboard"), true).toBool());
        }
        {
            const QSignalBlocker b(autoReconnectSw_);
            autoReconnectSw_->setChecked(s.value(QStringLiteral("autoReconnect"), true).toBool());
        }
        {
            const QSignalBlocker b(audioRouteSel_);
            audioRouteSel_->setCurrentIndex(s.value(QStringLiteral("audioRoute"), 0).toInt());
        }
        {
            const QSignalBlocker b(transportSel_);
            transportSel_->setCurrentIndex(s.value(QStringLiteral("transport"), 0).toInt());
        }
        {
            const QSignalBlocker b(mirrorSel_);
            mirrorSel_->setCurrentIndex(s.value(QStringLiteral("mirror"), false).toBool() ? 1 : 0);
        }
        {
            const QSignalBlocker b(codecSel_);
            codecSel_->setCurrentIndex(s.value(QStringLiteral("codec"), 0).toInt());
        }
        {
            const QSignalBlocker b(scalingSel_);
            scalingSel_->setCurrentIndex(s.value(QStringLiteral("scaling"), 0).toInt());
        }
        {
            const QSignalBlocker b(fpsSel_);
            fpsSel_->setCurrentIndex(s.value(QStringLiteral("fpsIdx"), 1).toInt());
        }
        {
            const QSignalBlocker b(bitrateSel_);
            bitrateSel_->setCurrentIndex(s.value(QStringLiteral("bitrateIdx"), 0).toInt());
        }
        s.endGroup();
    }

    void ClientWorkspace::saveSettings() const
    {
        QSettings s(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
        s.beginGroup(QStringLiteral("client"));
        s.setValue(QStringLiteral("host"), hostEdit_->text().trimmed());
        s.setValue(QStringLiteral("port"), portSpin_->value());
        s.setValue(QStringLiteral("psk"), pskEdit_->text().trimmed());
        s.setValue(QStringLiteral("allowControl"), allowControlSw_->isChecked());
        s.setValue(QStringLiteral("clipboard"), clipboardSw_->isChecked());
        s.setValue(QStringLiteral("autoReconnect"), autoReconnectSw_->isChecked());
        s.setValue(QStringLiteral("audioRoute"), audioRouteSel_->currentIndex());
        s.setValue(QStringLiteral("transport"), transportSel_->currentIndex());
        s.setValue(QStringLiteral("mirror"), mirrorSel_->currentIndex() == 1);
        s.setValue(QStringLiteral("codec"), codecSel_->currentIndex());
        s.setValue(QStringLiteral("scaling"), scalingSel_->currentIndex());
        s.setValue(QStringLiteral("fpsIdx"), fpsSel_->currentIndex());
        s.setValue(QStringLiteral("bitrateIdx"), bitrateSel_->currentIndex());
        s.endGroup();
    }

    void ClientWorkspace::connectTo(const QString &host, quint16 port, const QByteArray &psk)
    {
        hostEdit_->setText(host);
        if (port > 0)
            portSpin_->setValue(port);
        if (!psk.isEmpty())
            pskEdit_->setText(QString::fromUtf8(psk));
        saveSettings();
        startSession();
    }

    void ClientWorkspace::pastePairingUri()
    {
        const QClipboard *cb = QGuiApplication::clipboard();
        const QString text = cb ? cb->text().trimmed() : QString();
        const QUrl url(text);
        if (url.scheme() == QStringLiteral("tethrlink") && url.host() == QStringLiteral("pair"))
        {
            const QUrlQuery q(url);
            const QString psk = q.queryItemValue(QStringLiteral("psk")).trimmed();
            const QString host = q.queryItemValue(QStringLiteral("host")).trimmed();
            const int port = q.queryItemValue(QStringLiteral("port")).toInt();
            if (!host.isEmpty())
                hostEdit_->setText(host);
            if (port >= 1024 && port <= 65535)
                portSpin_->setValue(port);
            if (!psk.isEmpty())
                pskEdit_->setText(psk);
            saveSettings();
            detailLabel_->setText(QStringLiteral("已从剪贴板导入配对信息，点「连接主机」即可连接"));
            emit logLine(QStringLiteral("[客户端] 已解析配对链接：%1:%2").arg(host).arg(port));
            return;
        }
        detailLabel_->setText(
            QStringLiteral("剪贴板里没有 tethrlink://pair?... 配对链接，请先在对方「配对」页复制"));
    }

    void ClientWorkspace::startSession()
    {
        userStopped_ = false;
        const QString host = stripPort(hostEdit_->text().trimmed());
        const QByteArray psk = pskEdit_->text().trimmed().toUtf8();
        if (host.isEmpty())
        {
            detailLabel_->setText(QStringLiteral("请先填写目标主机地址，或点「局域网发现」"));
            return;
        }
        if (psk.isEmpty())
        {
            detailLabel_->setText(QStringLiteral("请先填写对方「配对」页的预共享密钥（PSK）"));
            return;
        }

        delete decoder_;
        decoder_ = nullptr;
        decoderCodec_ = -1;

        static constexpr int kCodecMap[] = {proto::kPrefAuto, proto::kPrefH264, proto::kPrefH265,
                                            proto::kPrefAv1, proto::kPrefJpeg};

        SessionOptions opt;
        opt.host = host;
        opt.port = quint16(portSpin_->value());
        opt.psk = psk;
        if (host == lastHost_)
            opt.connect = discoveredConnect_;
        opt.fps = kFpsChoices[std::clamp(fpsSel_->currentIndex(), 0, 3)];
        opt.bitrateKbps = kBitrateChoices[std::clamp(bitrateSel_->currentIndex(), 0, 4)];
        opt.codecPref = kCodecMap[std::clamp(codecSel_->currentIndex(), 0, 4)];
        opt.mirror = (mirrorSel_->currentIndex() == 1);
        opt.clipboard = clipboardSw_->isChecked();
        opt.transport = SessionOptions::Transport(std::clamp(transportSel_->currentIndex(), 0, 2));
        opt.screen = QSize(2560, 1600);
        opt.deviceName = QStringLiteral("TethrLink-Desktop");
        if (!allowControlSw_->isChecked())
            opt.caps = 0;

        lastHost_ = host;
        lastPort_ = opt.port;
        saveSettings();
        session_.start(opt);
    }

    void ClientWorkspace::stopSession()
    {
        userStopped_ = true;
        cancelReconnect();
        session_.stop();
        setPhase(Phase::Idle, QStringLiteral("已断开"));
    }

    void ClientWorkspace::cancelReconnect()
    {
        reconnectAttempt_ = 0;
        if (reconnectTimer_)
            reconnectTimer_->stop();
    }

    void ClientWorkspace::scheduleReconnect()
    {
        if (!autoReconnectSw_->isChecked() || userStopped_ || lastHost_.isEmpty())
            return;
        constexpr int kMaxAttempts = 5;
        if (reconnectAttempt_ >= kMaxAttempts)
        {
            emit logLine(
                QStringLiteral("[客户端] 自动重连已放弃（连续 %1 次失败）").arg(kMaxAttempts));
            return;
        }
        if (!reconnectTimer_)
        {
            reconnectTimer_ = new QTimer(this);
            reconnectTimer_->setSingleShot(true);
            connect(reconnectTimer_, &QTimer::timeout, this, [this] {
                if (!userStopped_)
                    startSession();
            });
        }
        ++reconnectAttempt_;
        const int delayMs = std::min(1000 << (reconnectAttempt_ - 1), 8000);
        detailLabel_->setText(QStringLiteral("%1 秒后自动重连（第 %2 次）…")
                                  .arg(delayMs / 1000)
                                  .arg(reconnectAttempt_));
        reconnectTimer_->start(delayMs);
    }

    void ClientWorkspace::setPhase(Phase p, const QString &detail)
    {
        phase_ = p;
        const bool streaming = (p == Phase::Streaming);
        const bool busy = (p == Phase::Connecting);

        if (streaming)
        {
            stateLabel_->setText(QStringLiteral("已连接 %1:%2").arg(lastHost_).arg(lastPort_));
            chip_->setText(QStringLiteral("投屏中"));
            chip_->setTone(ui::Chip::Tone::Ok);
            reconnectAttempt_ = 0;
            if (reconnectTimer_)
                reconnectTimer_->stop();
            ensureViewer();
            if (mirrorSel_->currentIndex() == 1 && isSelfTarget())
            {
                detailLabel_->setText(QStringLiteral(
                    "提示：本机 + 镜像主屏会产生套娃画面，请切到「扩展屏」或连接其他电脑。"));
            }
            else if (!detail.isEmpty())
            {
                detailLabel_->setText(detail);
            }
        }
        else if (busy)
        {
            stateLabel_->setText(QStringLiteral("正在连接…"));
            chip_->setText(QStringLiteral("连接中"));
            chip_->setTone(ui::Chip::Tone::Accent);
            if (!detail.isEmpty())
                detailLabel_->setText(detail);
        }
        else if (p == Phase::Failed)
        {
            stateLabel_->setText(QStringLiteral("连接失败"));
            chip_->setText(QStringLiteral("断开"));
            chip_->setTone(ui::Chip::Tone::Danger);
            if (!detail.isEmpty())
                detailLabel_->setText(detail);
            closeViewer();
            scheduleReconnect();
        }
        else
        {
            stateLabel_->setText(QStringLiteral("未连接"));
            chip_->setText(QStringLiteral("空闲"));
            chip_->setTone(ui::Chip::Tone::Neutral);
            detailLabel_->setText(
                detail.isEmpty() ? QStringLiteral("填写目标主机地址与配对密钥后点击「连接主机」") :
                                   detail);
            if (tileFps_)
                tileFps_->setValue(QStringLiteral("—"));
            if (tileMbps_)
                tileMbps_->setValue(QStringLiteral("—"));
            if (tileSrc_)
                tileSrc_->setValue(QStringLiteral("—"));
            if (tileDrop_)
                tileDrop_->setValue(QStringLiteral("—"));
            closeViewer();
        }

        const bool active = streaming || busy;
        connectBtn_->setText(active ? QStringLiteral("断开连接") : QStringLiteral("连接主机"));
        connectBtn_->setObjectName(active ? QStringLiteral("danger") : QStringLiteral("primary"));
        connectBtn_->style()->unpolish(connectBtn_);
        connectBtn_->style()->polish(connectBtn_);
        openViewerBtn_->setEnabled(streaming);
    }

    bool ClientWorkspace::canControl() const
    {
        return hostInputAllowed_ && allowControlSw_ && allowControlSw_->isChecked();
    }

    void ClientWorkspace::syncControlUi()
    {
        const bool allowed = canControl();
        if (viewerCtrlBtn_)
        {
            if (!hostInputAllowed_)
            {
                viewerCtrlBtn_->setText(QStringLiteral("服务端仅观看"));
                viewerCtrlBtn_->setEnabled(false);
            }
            else
            {
                viewerCtrlBtn_->setEnabled(true);
                viewerCtrlBtn_->setText(allowControlSw_ && allowControlSw_->isChecked() ?
                                            QStringLiteral("控制:开") :
                                            QStringLiteral("仅观看"));
            }
        }
        if (viewer_)
        {
            const QString tag = !hostInputAllowed_ ? QStringLiteral(" [服务端仅观看]") :
                                !allowed           ? QStringLiteral(" [仅观看]") :
                                                     QString();
            viewer_->setWindowTitle(
                QStringLiteral("TethrLink 远控 — %1:%2%3").arg(lastHost_).arg(lastPort_).arg(tag));
        }
    }

    void ClientWorkspace::saveScreenshot()
    {
        if (lastFrame_.isNull())
        {
            emit logLine(QStringLiteral("[客户端] 暂无可保存的画面帧"));
            return;
        }
        QString base = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        if (base.isEmpty())
            base = QDir::homePath();
        const QString dirPath = base + QStringLiteral("/TethrLink");
        QDir().mkpath(dirPath);
        const QString filePath =
            dirPath + QStringLiteral("/tethrlink-%1.png")
                          .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
        if (lastFrame_.save(filePath, "PNG"))
        {
            if (auto *cb = QGuiApplication::clipboard())
                cb->setImage(lastFrame_);
            emit logLine(QStringLiteral("[客户端] 截图已保存并复制到剪贴板：%1").arg(filePath));
        }
        else
        {
            emit logLine(QStringLiteral("[客户端] 截图保存失败：%1").arg(filePath));
        }
    }

    void ClientWorkspace::bindView(StreamView *v)
    {
        if (!v)
            return;
        connect(v, &StreamView::pointerMoved, this, [this](float nx, float ny) {
            if (canControl())
                session_.pointerMove(nx, ny);
        });
        connect(v, &StreamView::pointerPressed, this, [this](int idx) {
            if (canControl())
                session_.pointerButton(idx, true);
        });
        connect(v, &StreamView::pointerReleased, this, [this](int idx) {
            if (canControl())
                session_.pointerButton(idx, false);
        });
        connect(v, &StreamView::axisMoved, this, [this](float dx, float dy) {
            if (canControl())
                session_.pointerAxis(dx, dy);
        });
        connect(v, &StreamView::keyTyped, this, [this](uint32_t cp) {
            if (canControl())
                session_.keyPress(cp);
        });
        connect(v, &StreamView::keyHid, this, [this](uint8_t usage, bool pressed) {
            if (canControl())
                session_.keyHid(usage, pressed);
        });
        connect(v, &StreamView::toggleFullscreenRequested, this, [this] {
            if (!viewer_)
                return;
            if (viewer_->isFullScreen())
                viewer_->showNormal();
            else
                viewer_->showFullScreen();
        });
        connect(v, &StreamView::exitFullscreenRequested, this, [this] {
            if (!viewer_)
                return;
            if (viewer_->isFullScreen())
                viewer_->showNormal();
            else
                closeViewer();
        });
    }

    void ClientWorkspace::ensureViewer()
    {
        if (viewer_)
        {
            viewer_->show();
            viewer_->raise();
            viewer_->activateWindow();
            syncControlUi();
            return;
        }
        viewer_ = new QWidget(nullptr);
        viewer_->setAttribute(Qt::WA_DeleteOnClose);
        viewer_->setWindowTitle(
            QStringLiteral("TethrLink 远控 — %1:%2").arg(lastHost_).arg(lastPort_));
        viewer_->resize(1280, 760);
        connect(viewer_, &QObject::destroyed, this, [this] {
            viewer_ = nullptr;
            viewerView_ = nullptr;
            viewerStatus_ = nullptr;
            viewerCtrlBtn_ = nullptr;
            viewerPrivacyBtn_ = nullptr;
            viewerAudioBtn_ = nullptr;
        });

        auto *l = new QVBoxLayout(viewer_);
        l->setContentsMargins(0, 0, 0, 0);
        l->setSpacing(0);

        // 视口顶部紧凑远控工具栏（常用控制一步直达，全屏时可一键隐藏）
        auto *bar = new QFrame(viewer_);
        bar->setStyleSheet(QStringLiteral(
            "QFrame { background:#111722; border-bottom:1px solid #263247; }"
            "QLabel { color:#C8D4E6; font-size:12px; }"
            "QPushButton { background:#1C2738; color:#E6EEF8; border:1px solid #2D3D56;"
            " border-radius:6px; padding:4px 10px; font-size:12px; }"
            "QPushButton:hover { background:#27364E; }"
            "QPushButton:disabled { color:#718096; background:#141C29; }"));
        auto *bl = new QHBoxLayout(bar);
        bl->setContentsMargins(10, 6, 10, 6);
        bl->setSpacing(6);

        viewerStatus_ = new QLabel(QStringLiteral("已连接"), bar);
        bl->addWidget(viewerStatus_);
        bl->addStretch(1);

        auto addBarBtn = [&](const QString &text, auto fn) -> QPushButton * {
            auto *b = new QPushButton(text, bar);
            b->setFocusPolicy(Qt::NoFocus);
            b->setCursor(Qt::PointingHandCursor);
            connect(b, &QPushButton::clicked, this, fn);
            bl->addWidget(b);
            return b;
        };

        viewerCtrlBtn_ = addBarBtn(QStringLiteral("控制:开"), [this] {
            if (!hostInputAllowed_)
                return;
            allowControlSw_->setChecked(!allowControlSw_->isChecked());
        });
        viewerPrivacyBtn_ = addBarBtn(
            privacySw_ && privacySw_->isChecked() ? QStringLiteral("隐私:开") :
                                                    QStringLiteral("隐私:关"),
            [this] {
                if (!canControl())
                    return;
                privacySw_->setChecked(!privacySw_->isChecked());
            });
        viewerAudioBtn_ = addBarBtn(
            audioRouteSel_ && audioRouteSel_->currentIndex() == 0 ? QStringLiteral("声音:本机") :
                                                                    QStringLiteral("声音:两边"),
            [this] {
                if (!audioRouteSel_)
                    return;
                audioRouteSel_->setCurrentIndex(audioRouteSel_->currentIndex() == 0 ? 1 : 0);
            });
        addBarBtn(QStringLiteral("Ctrl+Alt+Del"), [this] {
            if (canControl())
                session_.requestPower(5);
        });
        addBarBtn(QStringLiteral("任务管理器"), [this] {
            if (canControl())
                session_.tapKeys({0xE0, 0xE1, 0x29});
        });
        addBarBtn(QStringLiteral("锁屏"), [this] {
            if (canControl())
                session_.requestPower(3);
        });
        addBarBtn(QStringLiteral("截图"), [this] { saveScreenshot(); });
        addBarBtn(QStringLiteral("刷新"), [this] { session_.requestKeyframe(); });
        addBarBtn(QStringLiteral("全屏"), [this] {
            if (!viewer_)
                return;
            if (viewer_->isFullScreen())
                viewer_->showNormal();
            else
                viewer_->showFullScreen();
        });
        addBarBtn(QStringLiteral("断开"), [this] { stopSession(); });
        l->addWidget(bar);

        viewerView_ = new StreamView(viewer_);
        viewerView_->applyScalingIndex(scalingSel_->currentIndex());
        viewerView_->setPlaceholder(QStringLiteral("正在接收画面…"));
        if (!lastFrame_.isNull())
            viewerView_->setImage(lastFrame_);
        l->addWidget(viewerView_, 1);
        bindView(viewerView_);
        syncControlUi();

        viewer_->show();
        viewerView_->setFocus();
    }

    void ClientWorkspace::closeViewer()
    {
        if (!viewer_)
            return;
        QWidget *w = viewer_;
        viewer_ = nullptr;
        viewerView_ = nullptr;
        viewerStatus_ = nullptr;
        viewerCtrlBtn_ = nullptr;
        viewerPrivacyBtn_ = nullptr;
        viewerAudioBtn_ = nullptr;
        w->close();
    }

    void ClientWorkspace::startDiscovery()
    {
        if (!discovery_)
        {
            discovery_ = new QUdpSocket(this);
            if (!discovery_->bind(QHostAddress::AnyIPv4, 8765,
                                  QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint))
            {
                emit logLine(QStringLiteral("[客户端] 监听 UDP 8765 失败：%1")
                                 .arg(discovery_->errorString()));
                return;
            }
            connect(discovery_, &QUdpSocket::readyRead, this, [this] {
                while (discovery_->hasPendingDatagrams())
                {
                    QByteArray buf(int(discovery_->pendingDatagramSize()), '\0');
                    QHostAddress from;
                    discovery_->readDatagram(buf.data(), buf.size(), &from);
                    const auto doc = QJsonDocument::fromJson(buf);
                    if (!doc.isObject())
                        continue;
                    const auto o = doc.object();
                    if (o.value("app").toString() != QStringLiteral("TethrLink"))
                        continue;
                    const QString addr = from.toString();
                    if (addr.isEmpty())
                        continue;
                    const QString hex = o.value("connect").toString();
                    if (hex.size() == proto::kConnectLen * 2)
                    {
                        discoveredConnect_ = QByteArray::fromHex(hex.toLatin1());
                        lastHost_ = addr;
                    }
                    if (hostEdit_->text().trimmed().isEmpty())
                        hostEdit_->setText(addr);
                    const int p = o.value("port").toInt();
                    if (p >= 1024 && p <= 65535 && hostEdit_->text().trimmed() == addr)
                        portSpin_->setValue(p);
                    detailLabel_->setText(
                        QStringLiteral("发现主机：%1（%2）").arg(addr, o.value("name").toString()));
                    emit logLine(QStringLiteral("[客户端] 发现服务端 %1（%2）")
                                     .arg(addr, o.value("name").toString()));
                }
            });
        }
        detailLabel_->setText(QStringLiteral("正在监听局域网广播（UDP 8765）…"));
        emit logLine(QStringLiteral("[客户端] 正在监听 UDP 8765 广播…"));
    }

    void ClientWorkspace::startSubnetScan()
    {
        QString local;
        for (const NetLink &l : localLinks())
        {
            if (l.kind == NetLink::Lan || l.kind == NetLink::Usb)
            {
                local = l.addr;
                break;
            }
        }
        if (local.isEmpty())
        {
            detailLabel_->setText(QStringLiteral("未找到可扫描的局域网或 USB 网卡"));
            return;
        }
        if (!scanner_)
        {
            scanner_ = new SubnetScanner(this);
            connect(scanner_, &SubnetScanner::found, this, [this](const QString &addr) {
                hostEdit_->setText(addr);
                detailLabel_->setText(QStringLiteral("扫描到可用主机：%1").arg(addr));
                emit logLine(QStringLiteral("[客户端] 网段扫描发现主机：%1").arg(addr));
            });
            connect(scanner_, &SubnetScanner::finished, this, [this](int count) {
                scanBtn_->setEnabled(true);
                if (count == 0)
                    detailLabel_->setText(QStringLiteral("网段扫描完成，未发现开放该端口的主机"));
            });
        }
        scanBtn_->setEnabled(false);
        detailLabel_->setText(QStringLiteral("正在扫描 %1 所在网段…").arg(local));
        scanner_->scan(local, quint16(portSpin_->value()));
    }

    void ClientWorkspace::refreshLinkInfo()
    {
        if (!linkInfo_)
            return;
        const QString h = stripPort(hostEdit_->text().trimmed());
        QStringList locals;
        for (const NetLink &l : localLinks())
            if (l.kind != NetLink::Loopback)
                locals << QStringLiteral("%1 (%2)").arg(l.addr, l.kindName());
        const QString localStr =
            locals.isEmpty() ? QStringLiteral("无可用网卡") : locals.join(QStringLiteral(" · "));
        if (h.isEmpty())
        {
            linkInfo_->setText(QStringLiteral("本机链路：%1").arg(localStr));
            return;
        }
        NetLink probe;
        probe.kind = classifyAddress(h);
        linkInfo_->setText(
            QStringLiteral("目标识别：%1  |  本机链路：%2").arg(probe.kindName(), localStr));
    }

    void ClientWorkspace::runSpeedTest()
    {
        const QString host = stripPort(hostEdit_->text().trimmed());
        if (host.isEmpty())
        {
            speedLabel_->setText(QStringLiteral("请先填写目标主机地址"));
            speedLabel_->setVisible(true);
            return;
        }
        const quint16 port = quint16(portSpin_->value() + 1);
        speedLabel_->setText(QStringLiteral("正在测速 %1:%2 …").arg(host).arg(port));
        speedLabel_->setVisible(true);

        auto *sock = new QTcpSocket(this);
        auto *timer = new QElapsedTimer;
        auto *bytes = new qint64(0);
        connect(sock, &QTcpSocket::connected, this, [sock, timer] {
            timer->start();
            sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        });
        connect(sock, &QTcpSocket::readyRead, this,
                [sock, bytes] { *bytes += sock->readAll().size(); });
        auto *deadline = new QTimer(sock);
        deadline->setSingleShot(true);
        connect(deadline, &QTimer::timeout, this, [this, sock, timer, bytes, port] {
            const double secs = std::max(0.001, timer->elapsed() / 1000.0);
            const double mbps = (*bytes * 8.0) / secs / 1e6;
            sock->abort();
            sock->deleteLater();
            delete timer;
            delete bytes;
            if (mbps < 0.2)
            {
                speedLabel_->setText(QStringLiteral("测速失败（端口 %1 无响应）").arg(port));
                return;
            }
            const int kbps = std::clamp(int(mbps * 1000 * 0.6), 3000, 45000);
            speedLabel_->setText(
                QStringLiteral("实测 %1 Mbps → 建议码率 %2 kbps").arg(mbps, 0, 'f', 1).arg(kbps));
        });
        sock->connectToHost(host, port);
        deadline->start(2200);
    }

    bool ClientWorkspace::isSelfTarget() const
    {
        const QString host = lastHost_.trimmed().toLower();
        if (host.isEmpty())
            return false;
        if (host == QStringLiteral("localhost") || host == QStringLiteral("::1")
            || host.startsWith(QStringLiteral("127.")))
            return true;
        for (const QHostAddress &a : QNetworkInterface::allAddresses())
            if (!a.isLoopback() && a.toString() == host)
                return true;
        return false;
    }
}  // namespace tl
