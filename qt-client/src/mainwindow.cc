#include "mainwindow.hh"

#include "ui/streamview.hh"
#include "ui/theme.hh"
#include "ui/widgets.hh"
#include "video/decoder.hh"

#include <page.hh>

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QMessageBox>
#include <QNetworkInterface>
#include <QPushButton>
#include <QStackedLayout>
#include <QStackedWidget>
#include <QTcpSocket>
#include <QTimer>
#include <QToolButton>
#include <QUdpSocket>
#include <QVBoxLayout>
#include <algorithm>
#include <cstdlib>

namespace tl
{
    namespace
    {
        const QString kSectionNames[] = {QStringLiteral("连接"), QStringLiteral("画面"),
                                         QStringLiteral("输入"), QStringLiteral("系统"),
                                         QStringLiteral("诊断"), QStringLiteral("会话")};
    }

    /** ── MainWindow ─────────────────────────────────────────────────────────── */
    MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
    {
        settings_.load();
        buildShell();
        buildSections();

        connect(&session_, &Session::stateChanged, this,
                [this](Session::State s, const QString &detail) {
                    switch (s)
                    {
                    case Session::State::Streaming: setPhase(Phase::Streaming, detail); break;
                    case Session::State::Error: setPhase(Phase::Failed, detail); break;
                    case Session::State::Idle: setPhase(Phase::Idle, detail); break;
                    default: setPhase(Phase::Connecting, detail); break;
                    }
                    diag_->appendLog(QStringLiteral("[%1] %2").arg(
                        QDateTime::currentDateTime().toString("HH:mm:ss"), detail));
                });

        connect(&session_, &Session::frameReady, this,
                [this](const QByteArray &payload, int codec) {
                    // 解码器按**实际收到的帧**选编码，不再靠握手前的猜测：
                    // 以前这里拿 session_.codec() 和 payload 的 codec 比，两边永远
                    // 相等，于是 H.265 的帧被送进 H.264 解码器 —— 满屏
                    // "no frame! / non-existing PPS"，画面全黑。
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
                    ++decodedFrames_;
                    lastFrame_ = img;  // 观看窗口刚建出来时先摆一帧，不闪黑
                    if (viewerView_)
                        viewerView_->setImage(img);
                    static int frames = 0;
                    if (++frames % 60 == 0)
                        qInfo("[qt-client] 已解码 %d 帧，最近一帧 %dx%d", frames, img.width(),
                              img.height());
                });

        connect(&session_, &Session::statsUpdated, this, [this](const StreamStats &st) {
            diag_->updateStats(st);
            if (sessionPage_)
                sessionPage_->setStats(QStringLiteral("画面 %1 fps · %2 Mbps · 源 %3 fps")
                                           .arg(st.fps)
                                           .arg(double(st.mbps), 0, 'f', 1)
                                           .arg(st.srcFps));
        });
        connect(&session_, &Session::logLine, diag_, &DiagSection::appendLog);

        connect(connect_, &ConnectSection::connectRequested, this, &MainWindow::startSession);
        connect(connect_, &ConnectSection::disconnectRequested, this, &MainWindow::stopSession);
        connect(connect_, &ConnectSection::discoverRequested, this, &MainWindow::startDiscovery);
        connect(video_, &VideoSection::changed, this, &MainWindow::applyScaling);
        connect(video_, &VideoSection::speedTestRequested, this, &MainWindow::runSpeedTest);
        connect(system_, &SystemSection::pskGenerated, this, [this](const QByteArray &) {
            diag_->appendLog(QStringLiteral("已生成新的 PSK，记得同步到服务端"));
        });
        connect(input_, &InputSection::specialKey, this,
                [this](uint32_t cp) { session_.keyPress(cp); });
        connect(input_, &InputSection::changed, this, [this] {
            // 输入页现在只有「允许控制」开关；触控板那条路已经移除。
        });

        connect(sessionPage_, &SessionSection::comboRequested, this, [this](int id) {
            if (!settings_.allowControl)
            {
                diag_->appendLog(QStringLiteral("「允许控制」关着，快捷键没有发送"));
                return;
            }
            switch (id)
            {
            case 0: session_.tapKeys({0xE2, 0x2B}); break;        // Alt + Tab
            case 1: session_.tapKeys({0xE2, 0x3D}); break;        // Alt + F4
            case 2: session_.tapKeys({0xE3}); break;              // Super
            case 3: session_.tapKeys({0xE3, 0x07}); break;        // Super + D
            case 4: session_.tapKeys({0xE0, 0xE2, 0x17}); break;  // Ctrl + Alt + T
            default: return;
            }
            ++keyEvents_;
            diag_->appendLog(QStringLiteral("已发送远端快捷键 #%1").arg(id));
        });
        connect(sessionPage_, &SessionSection::audioRouteChanged, this,
                [this](int route) { session_.setAudioRoute(route); });
        connect(sessionPage_, &SessionSection::powerRequested, this,
                [this](int action) { session_.requestPower(action); });
        connect(sessionPage_, &SessionSection::openViewerRequested, this, &MainWindow::openViewer);

        status_->setText(QStringLiteral("未选择服务端"));

        // 输入自检：每秒把"已经发出去多少事件"刷到诊断页。
        // 点了没反应时，先看这个数字涨不涨 —— 涨说明发得出去、问题在服务端；
        // 不涨说明连窗口焦点都没拿到。
        auto *inputTick = new QTimer(this);
        inputTick->setInterval(1000);
        connect(inputTick, &QTimer::timeout, this,
                [this] { diag_->setInputCounts(pointerEvents_, keyEvents_); });
        inputTick->start();

        // 还没有记住地址的时候自动扫一下局域网/虚拟网里的服务端，
        // 省得每次开局先点「搜索服务端」。
        if (settings_.addressLast.isEmpty())
            startDiscovery();

        // 「启动后自动连接」以前只存了个布尔值，没有任何代码读它 —— 又一个摆设开关。
        // 命令行已经用 --connect 指定目标时不重复连。
        if (settings_.autoConnect && !settings_.addressLast.isEmpty()
            && !QCoreApplication::arguments().contains(QStringLiteral("--connect")))
        {
            QTimer::singleShot(500, this, &MainWindow::startSession);
        }
    }

    void MainWindow::buildShell()
    {
        // 只取主导航 + 内容 + 底栏：没有顶栏、也没有次级标签栏
        page_ = new app::ui::base::PageBase(
            app::ui::base::Region::PrimaryNav | app::ui::base::Region::Content
                | app::ui::base::Region::Footer,
            app::ui::base::PageBase::LayoutMode::LeftNavTopTabs, this);
        setCentralWidget(page_);

        // 左侧主导航：按参考里那套「设置面板」的样子做 —— 宽栏、
        // 图标在左文字在右、选中是整块圆角色块。之前是 64px 宽的
        // 图标在上小字在下的窄轨，跟参考差得远。
        static const ui::Icon kNavIcons[6] = {
            ui::Icon::Play,      // 连接
            ui::Icon::Display,   // 画面
            ui::Icon::Input,     // 输入
            ui::Icon::Key,       // 系统
            ui::Icon::Pulse,     // 诊断
            ui::Icon::Overview,  // 会话
        };
        auto *navHost = new QWidget;
        navHost->setObjectName(QStringLiteral("navHost"));
        navHost->setFixedWidth(212);
        auto *navLayout = new QVBoxLayout(navHost);
        navLayout->setContentsMargins(12, 14, 12, 14);
        navLayout->setSpacing(2);
        for (int i = 0; i < 6; ++i)
        {
            auto *b = new QToolButton(navHost);
            b->setObjectName(QStringLiteral("navWide"));
            b->setText(kSectionNames[i]);
            b->setIcon(QIcon(ui::iconPixmap(kNavIcons[i], 18, theme::color::textSecond)));
            b->setIconSize(QSize(18, 18));
            b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
            b->setCheckable(true);
            b->setAutoExclusive(true);
            b->setCursor(Qt::PointingHandCursor);
            b->setMinimumHeight(42);
            b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            // 选中时图标跟着文字一起变绿：QSS 只管得到文字颜色，
            // 图标是位图，得自己重画一张
            connect(b, &QAbstractButton::toggled, b, [b, i](bool on) {
                b->setIcon(QIcon(ui::iconPixmap(
                    kNavIcons[i], 18, on ? QColor(0x00, 0x70, 0x5F) : theme::color::textSecond)));
            });
            navLayout->addWidget(b);
            nav_.append(b);
            connect(b, &QAbstractButton::clicked, this, [this, i] { switchSection(i); });
        }
        navLayout->addStretch(1);
        navHost_ = navHost;
        page_->set_primary_nav_widget(navHost);

        // 顶部胶囊标签去掉：设置页的样子是"一页里若干分组往下排"，
        // 再顶一排标签只会把内容挤到看不见。secondary_nav 区域不取用即隐藏。

        stack_ = new QStackedWidget;
        page_->set_content_widget(stack_);

        auto *bar = new QWidget;
        bar->setObjectName(QStringLiteral("statusBar"));
        auto *bl = new QHBoxLayout(bar);
        bl->setContentsMargins(20, 6, 20, 6);
        status_ = new QLabel(QStringLiteral("未连接"));
        status_->setObjectName(QStringLiteral("statusText"));
        bl->addWidget(status_);
        bl->addStretch(1);
        auto *ver = new QLabel(QStringLiteral("TethrLink · Qt"));
        ver->setObjectName(QStringLiteral("statusText"));
        bl->addWidget(ver);
        statusBar_ = bar;
        page_->set_footer_widget(bar);

        nav_.first()->setChecked(true);
    }

    void MainWindow::buildSections()
    {
        connect_ = new ConnectSection(&settings_);
        video_ = new VideoSection(&settings_);
        input_ = new InputSection(&settings_);
        system_ = new SystemSection(&settings_);
        diag_ = new DiagSection;
        sessionPage_ = new SessionSection(&settings_);

        stack_->addWidget(connect_);
        stack_->addWidget(video_);
        stack_->addWidget(input_);
        stack_->addWidget(system_);
        stack_->addWidget(diag_);
        stack_->addWidget(sessionPage_);

        switchSection(0);
    }

    void MainWindow::switchSection(int index)
    {
        if (index < 0 || index >= stack_->count())
            return;
        // 断线时 stateChanged 会把界面拉回「连接」页；全屏窗口里还挂着视频，
        // 不收掉的话屏幕上会留一扇黑窗。
        if (viewer_ && index != 5)
            closeViewer();
        stack_->setCurrentIndex(index);
        if (index < nav_.size())
            nav_[index]->setChecked(true);
    }

    void MainWindow::bindView(StreamView *v)
    {
        if (!v)
            return;
        connect(v, &StreamView::pointerMoved, this, [this](float nx, float ny) {
            if (!settings_.allowControl)
                return;
            ++pointerEvents_;
            session_.pointerMove(nx, ny);
        });
        connect(v, &StreamView::pointerPressed, this, [this](int idx) {
            if (!settings_.allowControl)
                return;
            ++pointerEvents_;
            session_.pointerButton(idx, true);
        });
        connect(v, &StreamView::pointerReleased, this, [this](int idx) {
            if (!settings_.allowControl)
                return;
            ++pointerEvents_;
            session_.pointerButton(idx, false);
        });
        connect(v, &StreamView::axisMoved, this, [this](float dx, float dy) {
            if (!settings_.allowControl)
                return;
            ++pointerEvents_;
            session_.pointerAxis(dx, dy);
        });
        connect(v, &StreamView::keyTyped, this, [this](uint32_t cp) {
            if (!settings_.allowControl)
                return;
            ++keyEvents_;
            session_.keyPress(cp);
        });
        connect(v, &StreamView::keyHid, this, [this](uint8_t usage, bool pressed) {
            if (!settings_.allowControl)
                return;
            ++keyEvents_;
            session_.keyHid(usage, pressed);
        });
        connect(v, &StreamView::toggleFullscreenRequested, this, &MainWindow::ensureViewer);
        connect(v, &StreamView::exitFullscreenRequested, this, [this] { closeViewer(); });
    }

    void MainWindow::ensureViewer()
    {
        // 连上之后画面放到一扇**普通的独立窗口**里（有标题栏）。
        // 全屏/最大化交给 Qt 和窗口管理器：双击标题栏、按 Super+↑、或者窗口菜单
        // 都行 —— 不用我们自己做无边框全屏那套，那套在 Wayland 上问题一堆。
        if (viewer_)
        {
            viewer_->showNormal();
            viewer_->raise();
            viewer_->activateWindow();
            return;
        }

        viewer_ = new QWidget(nullptr);
        viewer_->setWindowTitle(QStringLiteral("TethrLink — 投屏"));
        viewer_->resize(1280, 760);

        auto *l = new QVBoxLayout(viewer_);
        l->setContentsMargins(0, 0, 0, 0);
        l->setSpacing(0);

        viewerView_ = new StreamView(viewer_);
        viewerView_->applyScalingIndex(settings_.scaling);
        viewerView_->setPlaceholder(QStringLiteral("正在接收画面…"));
        viewerView_->setImage(lastFrame_);
        l->addWidget(viewerView_);
        bindView(viewerView_);

        viewer_->show();
        viewerView_->setFocus();
    }

    void MainWindow::openViewer()
    {
        ensureViewer();
    }

    void MainWindow::closeViewer()
    {
        if (!viewer_)
            return;
        viewer_->hide();
        viewer_->deleteLater();
        viewer_ = nullptr;
        viewerView_ = nullptr;
    }

    void MainWindow::applyScaling()
    {
        if (viewerView_)
            viewerView_->applyScalingIndex(settings_.scaling);
    }

    void MainWindow::startSession()
    {
        userStopped_ = false;
        const QString host = settings_.addressLast.trimmed();
        if (host.isEmpty() || settings_.psk.isEmpty())
        {
            switchSection(0);
            return;
        }

        delete decoder_;
        decoder_ = nullptr;  // 等第一帧到了再按真实编码开解码器
        decoderCodec_ = -1;
        decodedFrames_ = 0;

        SessionOptions opt;
        opt.host = host;
        opt.port = quint16(settings_.port.toUInt());
        opt.psk = settings_.psk;
        // 发现过程拿到的机器指纹。手填地址（没收到广播）时为空，服务端会
        // 直接拒绝 —— 这是刻意的：不知道对面是哪台机器就不该连。
        opt.connect = discoveredConnect_;
        opt.fps = settings_.fps;
        opt.bitrateKbps = settings_.bitrate;
        opt.width = settings_.width;
        opt.height = settings_.height;
        opt.codecPref = settings_.codecPref;
        opt.mirror = settings_.mirror;
        opt.clipboard = settings_.syncClipboard;
        // 索引 → 枚举，两者定义顺序一致（见 pages.hh 的注释）。
        opt.transport = SessionOptions::Transport(qBound(0, settings_.transport, 2));
        opt.screen = QSize(2560, 1600);
        opt.deviceName = QStringLiteral("Qt-Client");
        // 关掉「允许控制」时连能力位都不带：服务端不建注入会话，
        // 才叫真的只看画面，而不是客户端自己憋着不发。
        if (!settings_.allowControl)
            opt.caps = 0;

        lastHost_ = host;
        lastPort_ = quint16(settings_.port.toUInt());
        session_.start(opt);
        setPhase(Phase::Connecting,
                 QStringLiteral("正在连接 %1:%2 …").arg(lastHost_).arg(lastPort_));
    }

    void MainWindow::stopSession()
    {
        // 主动断开是明确的意图：不要让"自动重连"把它又连回去
        userStopped_ = true;
        cancelReconnect();
        session_.stop();
        setPhase(Phase::Idle, QStringLiteral("已断开"));
    }

    void MainWindow::cancelReconnect()
    {
        reconnectAttempt_ = 0;
        if (reconnectTimer_)
            reconnectTimer_->stop();
    }

    void MainWindow::scheduleReconnect()
    {
        if (!settings_.autoReconnect || userStopped_ || lastHost_.isEmpty())
            return;
        constexpr int kMaxAttempts = 5;
        if (reconnectAttempt_ >= kMaxAttempts)
        {
            diag_->appendLog(QStringLiteral("自动重连已放弃（%1 次都失败），请手动检查服务端")
                                 .arg(kMaxAttempts));
            return;
        }

        if (!reconnectTimer_)
        {
            reconnectTimer_ = new QTimer(this);
            reconnectTimer_->setSingleShot(true);
            connect(reconnectTimer_, &QTimer::timeout, this, [this] {
                if (userStopped_)
                    return;
                setPhase(Phase::Connecting, QStringLiteral("正在重连 %1:%2（第 %3 次）…")
                                                .arg(lastHost_)
                                                .arg(lastPort_)
                                                .arg(reconnectAttempt_));
                startSession();
            });
        }

        ++reconnectAttempt_;
        // 1 / 2 / 4 / 8 / 8 秒：第一次失败常常是网络刚断，立刻重试最有效；
        // 之后逐步退避，避免服务端重启时被反复砸。
        const int delayMs = std::min(1000 << (reconnectAttempt_ - 1), 8000);
        connect_->setStatus(QStringLiteral("%1 秒后自动重连（第 %2 次）")
                                .arg(delayMs / 1000)
                                .arg(reconnectAttempt_),
                            false);
        diag_->appendLog(QStringLiteral("自动重连：%1 秒后第 %2 次尝试")
                             .arg(delayMs / 1000)
                             .arg(reconnectAttempt_));
        qInfo("[reconnect] attempt %d in %d ms", reconnectAttempt_, delayMs);
        reconnectTimer_->start(delayMs);
    }

    /** / 唯一的界面状态出口：所有页面、观看窗口、页脚都从这里改。 */
    void MainWindow::setPhase(Phase p, const QString &detail)
    {
        phase_ = p;
        const bool streaming = (p == Phase::Streaming);
        const bool busy = (p == Phase::Connecting);

        connect_->setBusy(busy);
        connect_->setConnected(streaming || p == Phase::Connecting);
        // 连接页只报"正在连接/失败"，空闲时留白 —— 当前状态由「会话」页说
        if (!detail.isEmpty() && p != Phase::Idle)
            connect_->setStatus(detail, streaming);
        else if (p == Phase::Idle)
            connect_->setStatus(QString(), false);

        if (sessionPage_)
        {
            sessionPage_->setState(detail.isEmpty() ? phaseText(p) : detail, streaming);
            sessionPage_->setTarget(lastHost_.isEmpty() ?
                                        QStringLiteral("还没选过服务端") :
                                        QStringLiteral("%1:%2").arg(lastHost_).arg(lastPort_));
        }

        status_->setText(lastHost_.isEmpty() ?
                             QStringLiteral("未选择服务端") :
                             QStringLiteral("%1:%2").arg(lastHost_).arg(lastPort_));

        // 同机 + 镜像 = 看着自己的投屏窗口，于是无限套娃。这不是 bug，
        // 但得告诉用户为什么、以及怎么绕开。
        if (sessionPage_)
        {
            if (streaming && settings_.mirror && isSelfTarget())
                sessionPage_->setNotice(
                    QStringLiteral("你连的是本机、并且选了「镜像主屏」—— 投屏窗口把自己也拍进去了，"
                                   "所以画面会无限套娃。改用扩展模式，或者从另一台机器连过来。"));
            else
                sessionPage_->setNotice(QString());
        }

        if (streaming)
        {
            // 连上了就说明重连成功，计数归零，下次断线重新从 1 秒开始
            if (reconnectAttempt_ > 0)
                qInfo("[reconnect] recovered after %d attempts", reconnectAttempt_);
            reconnectAttempt_ = 0;
            if (reconnectTimer_)
                reconnectTimer_->stop();
            ensureViewer();
            switchSection(5);
        }
        else
        {
            closeViewer();
        }
        if (p == Phase::Failed)
        {
            switchSection(0);
            scheduleReconnect();
        }
    }

    bool MainWindow::isSelfTarget() const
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

    QString MainWindow::phaseText(Phase p) const
    {
        switch (p)
        {
        case Phase::Idle: return QStringLiteral("未连接");
        case Phase::Connecting: return QStringLiteral("正在连接…");
        case Phase::Streaming: return QStringLiteral("已连接");
        case Phase::Failed: return QStringLiteral("连接失败");
        }
        return QStringLiteral("未连接");
    }

    void MainWindow::runSpeedTest()
    {
        if (lastHost_.isEmpty())
        {
            video_->setRecommendation(QStringLiteral("先连接一次，测速需要知道服务端地址"));
            return;
        }
        video_->setRecommendation(QStringLiteral("正在测速…"));

        auto *sock = new QTcpSocket(this);
        auto *timer = new QElapsedTimer;
        auto *bytes = new qint64(0);
        const quint16 port = quint16(lastPort_ + 1);  // 测速端点在 server_port + 1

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
                video_->setRecommendation(QStringLiteral("测速失败（端口 %1 无响应）").arg(port));
                return;
            }
            const int kbps = std::clamp(int(mbps * 1000 * 0.6), 3000, 45000);
            video_->setRecommendation(
                QStringLiteral("实测 %1 Mbps → 建议码率 %2 kbps（留 40% 余量）")
                    .arg(mbps, 0, 'f', 1)
                    .arg(kbps));
            settings_.bitrate = kbps;
            settings_.save();
            emit video_->changed();
        });

        sock->connectToHost(lastHost_, port);
        deadline->start(2200);
    }

    void MainWindow::autoConnect(const QString &host, quint16 port, const QByteArray &psk)
    {
        settings_.addressLast = host;
        settings_.port = QString::number(port);
        if (!psk.isEmpty())
            settings_.psk = psk;
        startSession();
    }

    void MainWindow::setSection(int index)
    {
        switchSection(index);
    }

    void MainWindow::sendTestClipboard()
    {
        if (QClipboard *cb = QGuiApplication::clipboard())
        {
            const QString text = QStringLiteral("TETHRLINK-CLIP-SELFTEST-%1")
                                     .arg(QDateTime::currentMSecsSinceEpoch());
            cb->setText(text);
            diag_->appendLog(QStringLiteral("自检：已写入本地剪贴板 %1").arg(text));
            qInfo("[clipboard] probe set %s", qPrintable(text));
        }
    }

    void MainWindow::sendTestPointer()
    {
        auto *t = new QTimer(this);
        t->setInterval(16);  // 60Hz
        connect(t, &QTimer::timeout, this, [this, flip = false]() mutable {
            flip = !flip;
            // 左上角 2px 内来回：客户端画面里几乎是看不见的
            session_.pointerMove(flip ? 0.0015f : 0.0030f, 0.0020f);
        });
        t->start();
        diag_->appendLog(QStringLiteral("自检：开始指针抖动"));
    }

    void MainWindow::sendTestKeys()
    {
        auto *v = viewerView_;
        if (!v)
            return;
        auto post = [v](int key, Qt::KeyboardModifiers mods, const QString &text) {
            QKeyEvent press(QEvent::KeyPress, key, mods, text);
            QCoreApplication::sendEvent(v, &press);
            QKeyEvent rel(QEvent::KeyRelease, key, mods, text);
            QCoreApplication::sendEvent(v, &rel);
        };
        // Ctrl 按下不松，再敲 C —— 这才是组合键的真实形态
        QKeyEvent ctrlDown(QEvent::KeyPress, Qt::Key_Control, Qt::ControlModifier);
        QCoreApplication::sendEvent(v, &ctrlDown);
        post(Qt::Key_C, Qt::ControlModifier, QStringLiteral("c"));
        QKeyEvent ctrlUp(QEvent::KeyRelease, Qt::Key_Control, Qt::NoModifier);
        QCoreApplication::sendEvent(v, &ctrlUp);
        diag_->appendLog(QStringLiteral("自检：已发送 Ctrl+C（物理键位）"));
    }

    void MainWindow::startDiscovery()
    {
        if (!discovery_)
        {
            discovery_ = new QUdpSocket(this);
            if (!discovery_->bind(QHostAddress::AnyIPv4, 8765,
                                  QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint))
            {
                // 常见原因：另一个客户端实例已经占着这个端口。
                // 不吭声的话表现就是"搜索服务端一直搜不到"。
                diag_->appendLog(
                    QStringLiteral("UDP 8765 占用失败（%1）：是不是还有另一个客户端在跑？")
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
                    // 机器指纹：握手里要回传，服务端拿它和自己的 uname 哈希比。
                    // 十六进制 → 32 字节；长度不对就当没收到，沿用上一份。
                    const auto connectHex = o.value("connect").toString();
                    if (connectHex.size() == proto::kConnectLen * 2)
                        discoveredConnect_ = QByteArray::fromHex(connectHex.toLatin1());
                    const QString addr = from.toString();
                    connect_->setDiscovered(addr);
                    diag_->appendLog(QStringLiteral("发现服务端 %1（%2，%3）")
                                         .arg(addr, o.value("name").toString(),
                                              o.value("resolution").toString()));
                }
            });
        }
        diag_->appendLog(QStringLiteral("正在监听 UDP 8765 的广播…"));
    }
}  // namespace tl
