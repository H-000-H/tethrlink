#include "ui/pages.hh"

#include "core/netcheck.hh"

#include "ui/theme.hh"
#include "ui/widgets.hh"

#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollArea>
#include <QSettings>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace tl
{
    void ClientSettings::load()
    {
        QSettings s(QStringLiteral("tethrlink"), QStringLiteral("qt-client"));
        addressLast = s.value("addr/last").toString();
        addressUsb = s.value("addr/usb").toString();
        addressWifi = s.value("addr/wifi").toString();
        addressManual = s.value("addr/manual").toString();
        port = s.value("net/port", "51137").toString();
        psk = s.value("net/psk").toByteArray();
        if (psk.isEmpty())
        {
            // 客户端和服务端常常就在同一台机器上（本地调试 / 自己的桌面机）。
            // 这种情况没必要让人把 ~/.config/tethrlink/psk 的内容手抄一遍。
            QFile local(QDir::homePath() + QStringLiteral("/.config/tethrlink/psk"));
            if (local.open(QIODevice::ReadOnly))
                psk = local.readAll().trimmed();
        }
        codecPref = s.value("video/codec", 0).toInt();
        fps = s.value("video/fps", 60).toInt();
        bitrate = s.value("video/bitrate", 0).toInt();
        width = s.value("video/w").toInt();
        height = s.value("video/h").toInt();
        mirror = s.value("video/mirror", false).toBool();
        scaling = s.value("video/scaling", 0).toInt();
        touchpad = s.value("input/touchpad", false).toBool();
        allowControl = s.value("input/allow", true).toBool();
        syncClipboard = s.value("input/clipboard", true).toBool();
        autoConnect = s.value("sys/autoconnect", false).toBool();
        autoReconnect = s.value("sys/autoreconnect", true).toBool();
        keepAwake = s.value("sys/keepawake", true).toBool();
        audioRoute = s.value("audio/route", 1).toInt();
        transport = s.value("net/transport", 0).toInt();
        if (transport < 0 || transport > 2)
            transport = 0;  // 配置文件被手改坏了就退回默认，别让界面索引越界
    }

    void ClientSettings::save() const
    {
        QSettings s(QStringLiteral("tethrlink"), QStringLiteral("qt-client"));
        s.setValue("addr/last", addressLast);
        s.setValue("addr/usb", addressUsb);
        s.setValue("addr/wifi", addressWifi);
        s.setValue("addr/manual", addressManual);
        s.setValue("net/port", port);
        s.setValue("net/psk", psk);
        s.setValue("video/codec", codecPref);
        s.setValue("video/fps", fps);
        s.setValue("video/bitrate", bitrate);
        s.setValue("video/w", width);
        s.setValue("video/h", height);
        s.setValue("video/mirror", mirror);
        s.setValue("video/scaling", scaling);
        s.setValue("input/touchpad", touchpad);
        s.setValue("input/allow", allowControl);
        s.setValue("input/clipboard", syncClipboard);
        s.setValue("sys/autoconnect", autoConnect);
        s.setValue("sys/autoreconnect", autoReconnect);
        s.setValue("sys/keepawake", keepAwake);
        s.setValue("audio/route", audioRoute);
        s.setValue("net/transport", transport);
    }

    /** ── SectionPage ────────────────────────────────────────────────────────── */
    SectionPage::SectionPage(QWidget *parent) : QWidget(parent)
    {
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(0, 0, 0, 0);
        stack_ = new QStackedWidget(this);
        v->addWidget(stack_);
        stack_->setStyleSheet("QStackedWidget { background: transparent; }");

        // 一页只有一条滚动条：设置页的样子是"若干个分组往下排"，
        // 不是"顶部一排胶囊标签，每个标签各一页"。后者在窗口小的时候
        // 会剩一大片空白，看着比服务器那边空得多。
        rootContent_ = new QWidget;
        rootCol_ = new QVBoxLayout(rootContent_);
        rootCol_->setContentsMargins(30, 10, 30, 26);
        rootCol_->setSpacing(20);
        stack_->addWidget(makeScroll(rootContent_));
    }

    QVBoxLayout *SectionPage::column()
    {
        auto *w = new QWidget;
        auto *v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(14);
        rootCol_->addWidget(w);
        return v;
    }

    void SectionPage::addPageHeader(const QString &title, const QString &desc)
    {
        auto *box = new QWidget;
        auto *v = new QVBoxLayout(box);
        v->setContentsMargins(0, 6, 0, 2);
        v->setSpacing(4);

        auto *h = new QLabel(title);
        h->setObjectName(QStringLiteral("h1"));
        v->addWidget(h);

        if (!desc.isEmpty())
        {
            auto *d = new QLabel(desc);
            d->setObjectName(QStringLiteral("muted"));
            d->setWordWrap(true);
            v->addWidget(d);
        }
        rootCol_->addWidget(box);
    }

    void SectionPage::finishPage()
    {
        rootCol_->addStretch(1);
    }

    void SectionPage::setSubIndex(int index)
    {
        if (index >= 0 && index < stack_->count())
            stack_->setCurrentIndex(index);
    }

    int SectionPage::subCount() const
    {
        return stack_->count();
    }

    QWidget *SectionPage::makeScroll(QWidget *content)
    {
        auto *area = new QScrollArea;
        area->setWidgetResizable(true);
        area->setFrameShape(QFrame::NoFrame);
        area->setStyleSheet("QScrollArea { background: transparent; }");
        // 只对内容页本身设透明；写成不带选择器的 "background: transparent" 会级联到
        // 所有子控件，把卡片和按钮的背景一起抹掉（踩过一次）。
        content->setObjectName(QStringLiteral("pageContent"));
        content->setStyleSheet("QWidget#pageContent { background: transparent; }");
        area->setWidget(content);
        return area;
    }

    namespace
    {
        QLabel *muted(const QString &text)
        {
            auto *l = new QLabel(text);
            l->setObjectName(QStringLiteral("muted"));
            l->setWordWrap(true);
            return l;
        }
    }  // namespace

    /** ── ConnectSection ─────────────────────────────────────────────────────── */
    ConnectSection::ConnectSection(ClientSettings *settings, QWidget *parent)
        : SectionPage(parent),
          settings_(settings)
    {
        addPageHeader(QStringLiteral("连接"),
                      QStringLiteral("选一种接入方式，填上服务端地址与预共享密钥"));

        // 不假定哪一端是"服务端"：现在 PC 既能自己当服务端，也可能连平板。
        const QString hints[3] = {
            QStringLiteral(
                "任一端开「USB 网络共享」，另一端填共享网段的地址（常见 192.168.42.x）。"),
            QStringLiteral("同一局域网，或两端都在同一个虚拟组网里（EasyTier / Tailscale / "
                           "ZeroTier / WireGuard 等）。"),
            QStringLiteral("任意可达地址：域名、IPv6、adb reverse 端口。")};
        const QString stored[3] = {settings_->addressUsb, settings_->addressWifi,
                                   settings_->addressManual};

        auto *col = column();

        // ── 接入方式 ────────────────────────────────────────────────────────
        auto *c1 = new ui::Card(QStringLiteral("接入方式"));
        auto *seg = new ui::SegmentedControl(
            {QStringLiteral("USB"), QStringLiteral("Wi-Fi"), QStringLiteral("手动")});
        c1->body()->addWidget(seg);

        auto *hint = muted(hints[0]);
        addr_ = new QLineEdit;
        // 占位文字必须跟着接入方式变：Wi-Fi 模式下还提示 192.168.42.129
        // 只会让人以为"我该填这个"，而那是 USB 共享网段的例子。
        // static：下面几处 lambda 要用它，非 static 的局部变量要显式捕获，
        // 而这些 lambda 已经捕获了 this/stored/hints，再加一个没必要。
        static const char *kPlaceholders[3] = {"192.168.42.129", "100.x 或 192.168.x",
                                               "host 或 host:port"};
        addr_->setPlaceholderText(QString::fromUtf8(kPlaceholders[0]));
        addr_->setMinimumHeight(44);
        // 地址带出顺序：上次连过的 → 三种接入里第一个有值的 → 留空
        // （以前只在内存里记着，关掉客户端就得重打一遍，这就是"打不开/连不上"的来源）
        QString initial = settings_->addressLast;
        for (int i = 0; i < 3; ++i)
            if (!stored[i].isEmpty() && initial.isEmpty())
            {
                initial = stored[i];
                source_ = i;
                seg->setCurrentIndex(i);
            }
        if (!initial.isEmpty())
        {
            addr_->setText(initial);
            // 接入方式跟着地址走：地址是最硬的事实，标签错了只会误导。
            // 安卓那边记过"Wi-Fi 模式里填 100.x"这类错位，这里直接纠正。
            const auto kind = tl::classifyAddress(initial);
            if (kind == tl::NetLink::Usb)
                source_ = 0;
            else if (kind == tl::NetLink::Lan || kind == tl::NetLink::Tailscale)
                source_ = 1;
            seg->setCurrentIndex(source_);
            hint->setText(hints[source_]);
            addr_->setPlaceholderText(QString::fromUtf8(kPlaceholders[source_]));
        }
        else
        {
            // 没地址时看本机：插着 USB 共享就默认 USB，否则 Wi-Fi
            bool hasUsb = false;
            for (const tl::NetLink &l : tl::localLinks())
                if (l.kind == tl::NetLink::Usb)
                {
                    hasUsb = true;
                    break;
                }
            source_ = hasUsb ? 0 : 1;
            seg->setCurrentIndex(source_);
            hint->setText(hints[source_]);
            addr_->setPlaceholderText(QString::fromUtf8(kPlaceholders[source_]));
        }
        c1->body()->addWidget(addr_);
        c1->body()->addWidget(hint);

        // 本机链路体检：安卓那边靠遍历网卡判断"线缆这一半通没通"，
        // 这里做同一件事，并把"填的地址和选的接入方式对不上"直接说出来。
        linkInfo_ = new QLabel;
        linkInfo_->setObjectName(QStringLiteral("muted"));
        linkInfo_->setWordWrap(true);
        c1->body()->addWidget(linkInfo_);
        col->addWidget(c1);

        scanner_ = new tl::SubnetScanner(this);
        connect(scanner_, &tl::SubnetScanner::found, this, [this](const QString &ip) {
            if (addr_->text().trimmed().isEmpty())
                addr_->setText(ip);
            setStatus(QStringLiteral("找到服务端：%1").arg(ip), true);
        });
        connect(scanner_, &tl::SubnetScanner::finished, this, [this](int n) {
            if (discoverBtn_)
            {
                discoverBtn_->setEnabled(true);
                discoverBtn_->setText(QStringLiteral("搜索服务端"));
            }
            if (n == 0)
                setStatus(QStringLiteral("本网段没扫到服务端 —— 确认服务端已启动、"
                                         "防火墙放行 51137"),
                          false);
            else
                setStatus(QStringLiteral("找到 %1 个服务端").arg(n), true);
            refreshLinkInfo();
        });

        connect(addr_, &QLineEdit::textChanged, this, [this] { refreshLinkInfo(); });
        refreshLinkInfo();
        connect(addr_, &QLineEdit::editingFinished, this, [this] {
            settings_->addressLast = addr_->text().trimmed();
            settings_->save();
        });

        // ── 安全与端口 ──────────────────────────────────────────────────────
        auto *c2 = new ui::Card(QStringLiteral("安全与端口"));
        // 密钥不是"每次都要填"的东西：两端各存一份，一致就能连上。
        // 所以默认只显示状态，点一下才展开输入框 —— 常驻一个满是圆点的
        // 密码框，看着像每次都要求人重新输入。
        const bool hasPsk = !settings_->psk.isEmpty();
        auto *pskBtn = new QPushButton(hasPsk ? QStringLiteral("更换") : QStringLiteral("填写"));
        pskBtn->setObjectName(QStringLiteral("ghost"));
        pskBtn->setCursor(Qt::PointingHandCursor);
        c2->body()->addWidget(
            ui::row(QStringLiteral("预共享密钥"),
                    hasPsk ? QStringLiteral("已保存 · 与服务端 ~/.config/tethrlink/psk 一致即可") :
                             QStringLiteral("还没有密钥：填服务端 ~/.config/tethrlink/psk 的内容"),
                    pskBtn));
        psk_ = new QLineEdit;
        psk_->setEchoMode(QLineEdit::Password);
        psk_->setPlaceholderText(QStringLiteral("与服务端相同的 PSK"));
        psk_->setText(QString::fromUtf8(settings_->psk));
        psk_->setMinimumHeight(44);
        psk_->setVisible(!hasPsk);  // 已经有就收起，别挡视线
        c2->body()->addWidget(psk_);
        connect(pskBtn, &QPushButton::clicked, this, [this] {
            psk_->setVisible(true);
            psk_->setFocus();
            psk_->selectAll();
        });

        port_ = new QComboBox;
        port_->setEditable(true);
        // 51137 是唯一的服务端口；51138 是测速、51139 控制、51140 音频，
        // 都由服务端自己用，列在这里会让人以为可以随便换。
        port_->addItems({"51137"});
        port_->setCurrentText(settings_->port);
        c2->body()->addWidget(
            ui::row(QStringLiteral("端口"), QStringLiteral("默认 51137；音频自动用 +3"), port_));
        col->addWidget(c2);

        // ── 画面传输 ────────────────────────────────────────────────────────
        // 这不是"高级选项"：校园网只放行 UDP，USB 共享上 TCP 反而更快，
        // 两种都是日常会遇到的场景。默认 UDP 优先，出事自动退回 TCP。
        auto *c3 = new ui::Card(QStringLiteral("画面传输"));
        auto *tseg = new ui::SegmentedControl(
            {QStringLiteral("UDP 优先"), QStringLiteral("仅 TCP"), QStringLiteral("仅 UDP")});
        tseg->setCurrentIndex(settings_->transport);
        c3->body()->addWidget(tseg);
        auto *thint = muted(QString());
        c3->body()->addWidget(thint);

        // 文案随选项变：一段话说清「它为什么重要」，比列协议名词有用。
        // 这里的立场要明确 —— 默认用 UDP 不是为了跨网段，而是因为视频
        // 本来就不该走 TCP。
        const QString tHints[3] = {
            QStringLiteral("画面走 UDP。丢一个包只丢那一帧，后面的照常到，"
                           "靠补片和关键帧兜住 —— 不会因为一次丢包把码率和"
                           "帧率一起拽下去。同网段直连，跨网段自动打洞。"),
            QStringLiteral("画面强制走 TCP。重传和排序交给内核，一条路上只需"
                           "排查一件事。适合确认「卡顿是不是 UDP 被限速了」，"
                           "但丢包时会有明显停顿。"),
            QStringLiteral("只走 UDP，连不上直接报错、不退回 TCP。用来确认"
                           "「到底是 UDP 这条路不通，还是服务端没开」。")};
        thint->setText(tHints[settings_->transport]);
        col->addWidget(c3);

        connect(tseg, &ui::SegmentedControl::currentChanged, this, [this, thint, tHints](int i) {
            settings_->transport = i;
            settings_->save();
            thint->setText(tHints[i]);
            // 不用通知主窗口：本页的参数一律连的时候从 ClientSettings 读，
            // 而传输方式本来就是握手时定的，改了也得重连才生效。
        });

        // ── 动作 ────────────────────────────────────────────────────────────
        auto *actions = new QWidget;
        auto *ah = new QHBoxLayout(actions);
        ah->setContentsMargins(0, 4, 0, 0);
        ah->setSpacing(12);
        discoverBtn_ = new QPushButton(QStringLiteral("搜索服务端"));
        discoverBtn_->setObjectName(QStringLiteral("ghost"));
        discoverBtn_->setCursor(Qt::PointingHandCursor);
        actionBtn_ = new QPushButton(QStringLiteral("连接"));
        actionBtn_->setObjectName(QStringLiteral("primary"));
        actionBtn_->setCursor(Qt::PointingHandCursor);
        actionBtn_->setMinimumHeight(46);
        ah->addWidget(discoverBtn_);
        ah->addStretch(1);
        ah->addWidget(actionBtn_);
        col->addWidget(actions);

        status_ = new QLabel;  // 只放"进行中/失败"这类临时信息，空闲时留白
        status_->setObjectName(QStringLiteral("muted"));
        col->addWidget(status_);

        connect(seg, &ui::SegmentedControl::currentChanged, this,
                [this, stored, hints, hint](int i) {
                    // 先保存当前这一种，再切换到新的一种
                    if (source_ == 0)
                        settings_->addressUsb = addr_->text().trimmed();
                    else if (source_ == 1)
                        settings_->addressWifi = addr_->text().trimmed();
                    else
                        settings_->addressManual = addr_->text().trimmed();
                    source_ = i;
                    addr_->setText(stored[i]);
                    hint->setText(hints[i]);
                    addr_->setPlaceholderText(QString::fromUtf8(kPlaceholders[i]));
                    settings_->save();
                    refreshLinkInfo();
                });
        connect(discoverBtn_, &QPushButton::clicked, this, [this] {
            // 两条路一起走：UDP 广播（服务端在广播就秒回）+ TCP 扫 /24
            // （USB 网络共享下广播常常到不了，而 IP 每次插拔都可能变）
            emit discoverRequested();
            startSubnetScan();
        });
        connect(actionBtn_, &QPushButton::clicked, this, [this] {
            if (connected_)
            {
                emit disconnectRequested();
                return;
            }
            const QString host = addr_->text().trimmed();
            if (host.isEmpty())
            {
                setStatus(QStringLiteral("先填服务端地址"), false);
                addr_->setFocus();
                return;
            }
            if (settings_->psk.isEmpty())
            {
                // 没密钥握手必然失败，与其等超时不如当场说清楚
                setStatus(QStringLiteral("还没有预共享密钥：点上面的「填写」"), false);
                psk_->setVisible(true);
                psk_->setFocus();
                return;
            }
            // 页面只把"用户确认过的东西"写进 settings，然后把球踢给主窗口
            if (source_ == 0)
                settings_->addressUsb = host;
            else if (source_ == 1)
                settings_->addressWifi = host;
            else
                settings_->addressManual = host;
            settings_->addressLast = host;
            settings_->port = port_->currentText();
            if (psk_->isVisible())
                settings_->psk = psk_->text().toUtf8();
            settings_->save();
            emit connectRequested();
        });

        finishPage();
    }

    void ConnectSection::setBusy(bool busy)
    {
        busy_ = busy;
        if (actionBtn_)
        {
            actionBtn_->setEnabled(!busy);
            if (busy)
                actionBtn_->setText(QStringLiteral("正在连接…"));
            else
                actionBtn_->setText(connected_ ? QStringLiteral("断开") : QStringLiteral("连接"));
        }
        if (discoverBtn_)
            discoverBtn_->setEnabled(!busy && !connected_);
    }

    void ConnectSection::setConnected(bool connected)
    {
        connected_ = connected;
        if (busy_ || !actionBtn_)
            return;
        actionBtn_->setText(connected ? QStringLiteral("断开") : QStringLiteral("连接"));
        actionBtn_->setObjectName(connected ? QStringLiteral("danger") : QStringLiteral("primary"));
        // 改了 objectName 要重新 polish，否则样式不跟着变
        actionBtn_->style()->unpolish(actionBtn_);
        actionBtn_->style()->polish(actionBtn_);
        if (discoverBtn_)
            discoverBtn_->setEnabled(!connected);
        // 连上之后地址/密钥不该还能改（改了也不会作用到当前会话）
        if (addr_)
            addr_->setEnabled(!connected);
        if (psk_)
            psk_->setEnabled(!connected);
        if (port_)
            port_->setEnabled(!connected);
    }

    void ConnectSection::setStatus(const QString &text, bool ok)
    {
        if (!status_)
            return;
        status_->setText(text);
        status_->setStyleSheet(ok ? "color:#12B86B;" : "color:#8B909A;");
    }

    void ConnectSection::setDiscovered(const QString &addr)
    {
        if (addr_ && addr_->text().isEmpty())
            addr_->setText(addr);
        setStatus(QStringLiteral("已发现服务端：%1").arg(addr), true);
        refreshLinkInfo();
    }

    void ConnectSection::refreshLinkInfo()
    {
        if (!linkInfo_)
            return;

        const QString host = tl::stripPort(addr_->text());
        if (host.isEmpty())
        {
            // 没有地址时列出本机链路 —— 让人一眼看出"线插上了没有"
            QStringList parts;
            for (const tl::NetLink &l : tl::localLinks())
            {
                if (l.kind == tl::NetLink::Loopback)
                    continue;
                parts << QStringLiteral("%1 %2").arg(l.kindName(), l.addr);
            }
            linkInfo_->setStyleSheet(QStringLiteral("color:#6B7280;"));
            linkInfo_->setText(
                parts.isEmpty() ?
                    QStringLiteral("本机没有可用网卡 —— 检查网络连接") :
                    QStringLiteral("本机链路：%1").arg(parts.join(QStringLiteral(" · "))));
            return;
        }

        const auto kind = tl::classifyAddress(host);
        const QString kindText = [kind] {
            switch (kind)
            {
            case tl::NetLink::Usb: return QStringLiteral("USB 网络共享");
            case tl::NetLink::Tailscale: return QStringLiteral("VPN 组网");
            case tl::NetLink::Lan: return QStringLiteral("局域网");
            case tl::NetLink::Loopback: return QStringLiteral("本机回环");
            default: return QStringLiteral("未知（域名或外部地址）");
            }
        }();

        // 和"接入方式"对不上时直接指出来。安卓那边记过两种真实错位：
        // Wi-Fi 模式里填 100.x（其实是 Tailscale）、USB 模式里填局域网地址。
        QString warning;
        if (source_ == 0 && (kind == tl::NetLink::Lan || kind == tl::NetLink::Tailscale))
            warning = QStringLiteral("　·　不是 USB 共享网段，建议切到「Wi-Fi」");
        else if (source_ == 1 && kind == tl::NetLink::Usb)
            warning = QStringLiteral("　·　这是 USB 共享网段，建议切到「USB」");

        if (warning.isEmpty())
        {
            linkInfo_->setStyleSheet(QStringLiteral("color:#6B7280;"));
            linkInfo_->setText(QStringLiteral("这个地址看起来走 %1").arg(kindText));
        }
        else
        {
            linkInfo_->setStyleSheet(QStringLiteral("color:#B4560E;"));
            linkInfo_->setText(QStringLiteral("这个地址看起来走 %1%2").arg(kindText, warning));
        }
    }

    void ConnectSection::startSubnetScan()
    {
        if (!scanner_)
            return;
        if (scanner_->isRunning())
        {
            scanner_->cancel();
            return;
        }

        QString host = tl::stripPort(addr_->text());
        if (host.isEmpty())
        {
            // 没填地址时按本机链路自动挑一条：USB 优先（多半是插着线在配）
            for (const tl::NetLink &l : tl::localLinks())
                if (l.kind == tl::NetLink::Usb)
                {
                    host = l.addr;
                    break;
                }
            if (host.isEmpty())
                for (const tl::NetLink &l : tl::localLinks())
                    if (l.kind == tl::NetLink::Lan)
                    {
                        host = l.addr;
                        break;
                    }
        }
        if (host.isEmpty())
        {
            setStatus(QStringLiteral("没有可扫描的本机地址"), false);
            return;
        }
        if (tl::classifyAddress(host) == tl::NetLink::Tailscale)
        {
            setStatus(QStringLiteral("虚拟组网是点对点地址，直接连接即可，不需要扫网段"), false);
            return;
        }

        if (discoverBtn_)
        {
            discoverBtn_->setEnabled(false);
            discoverBtn_->setText(QStringLiteral("扫描中…"));
        }
        setStatus(QStringLiteral("正在扫描 %1.0/24 …").arg(host.section(QLatin1Char('.'), 0, 2)),
                  false);
        scanner_->scan(host, quint16(port_->currentText().toUInt()));
    }

    /** ── VideoSection ───────────────────────────────────────────────────────── */
    VideoSection::VideoSection(ClientSettings *settings, QWidget *parent)
        : SectionPage(parent),
          settings_(settings)
    {
        addPageHeader(QStringLiteral("画面"),
                      QStringLiteral("编码、画质与适配方式，改动在下次连接生效"));

        // 显示
        {
            auto *col = column();
            auto *card = new ui::Card(QStringLiteral("显示模式"));
            auto *mirror = new ui::Switch;
            mirror->setChecked(settings_->mirror);
            card->body()->addWidget(ui::row(QStringLiteral("镜像主屏"),
                                            QStringLiteral("关闭时为扩展副屏（新建虚拟显示器）"),
                                            mirror));
            col->addWidget(card);
            col->addWidget(
                muted(QStringLiteral("切换显示模式会让服务端重建虚拟屏，需要重新连接。")));

            connect(mirror, &ui::Switch::toggled, this, [this](bool on) {
                settings_->mirror = on;
                settings_->save();
                emit changed();
            });
        }

        // 编码
        {
            auto *col = column();

            auto *c1 = new ui::Card(QStringLiteral("编码方式"));
            auto *codec = new ui::SegmentedControl({QStringLiteral("自动"), QStringLiteral("H.264"),
                                                    QStringLiteral("JPEG"), QStringLiteral("H.265"),
                                                    QStringLiteral("AV1")});
            codec->setCurrentIndex(settings_->codecPref);
            c1->body()->addWidget(codec);
            col->addWidget(c1);

            auto *c2 = new ui::Card(QStringLiteral("画质"));
            auto *fpsRow = new QWidget;
            auto *fh = new QHBoxLayout(fpsRow);
            fh->setContentsMargins(0, 0, 0, 0);
            auto *fps = new QSlider(Qt::Horizontal);
            fps->setRange(15, 120);
            fps->setValue(settings_->fps);
            auto *fpsVal = new QLabel(QStringLiteral("%1").arg(settings_->fps));
            fpsVal->setObjectName(QStringLiteral("h3"));
            fpsVal->setMinimumWidth(34);
            fpsVal->setAlignment(Qt::AlignRight);
            fh->addWidget(fps, 1);
            fh->addWidget(fpsVal);
            c2->body()->addWidget(ui::row(QStringLiteral("帧率"), QString(), nullptr));
            c2->body()->addWidget(fpsRow);

            auto *bitrate = new QComboBox;
            bitrate->addItems({QStringLiteral("自动"), "3 Mbps", "6 Mbps", "10 Mbps", "16 Mbps",
                               "20 Mbps", "30 Mbps", "45 Mbps"});
            const int kbps[] = {0, 3000, 6000, 10000, 16000, 20000, 30000, 45000};
            for (int i = 0; i < 8; ++i)
                if (kbps[i] == settings_->bitrate)
                    bitrate->setCurrentIndex(i);
            c2->body()->addWidget(ui::row(QStringLiteral("码率"),
                                          QStringLiteral("自动时由服务端按链路自适应"), bitrate));

            auto *res = new QComboBox;
            res->addItems({QStringLiteral("自动"), QStringLiteral("720"), QStringLiteral("1080"),
                           QStringLiteral("1440"), QStringLiteral("自定义")});
            res->setToolTip(QStringLiteral("采集高度（像素），宽度由平板比例推出"));
            if (settings_->height > 0 && settings_->width == 0)
            {
                static const int heights[] = {0, 720, 1080, 1440};
                for (int i = 1; i < 4; ++i)
                    if (heights[i] == settings_->height)
                        res->setCurrentIndex(i);
            }
            else if (settings_->width > 0)
            {
                res->setCurrentIndex(4);
            }
            c2->body()->addWidget(ui::row(QStringLiteral("采集高度"),
                                          QStringLiteral("宽度随平板比例走，换设备不用改"), res));

            auto *customRow = new QWidget;
            auto *ch = new QHBoxLayout(customRow);
            ch->setContentsMargins(0, 0, 0, 0);
            ch->setSpacing(8);
            auto *wSpin = new QSpinBox, *hSpin = new QSpinBox;
            wSpin->setRange(320, 4096);
            hSpin->setRange(0, 4096);
            wSpin->setValue(settings_->width > 0 ? settings_->width : 1920);
            hSpin->setValue(settings_->height);
            ch->addWidget(wSpin);
            ch->addWidget(new QLabel(QStringLiteral("×")));
            ch->addWidget(hSpin);
            // 已有绝对尺寸配置说明上次选的是「自定义」，行要一起亮出来。
            customRow->setVisible(settings_->width > 0);
            c2->body()->addWidget(customRow);
            col->addWidget(c2);

            auto *c3 = new ui::Card(QStringLiteral("链路"));
            auto *test = new QPushButton(QStringLiteral("测速并推荐配置"));
            test->setObjectName(QStringLiteral("ghost"));
            test->setCursor(Qt::PointingHandCursor);
            recommend_ = muted(QStringLiteral("尚未测速"));
            c3->body()->addWidget(test);
            c3->body()->addWidget(recommend_);
            col->addWidget(c3);

            connect(codec, &ui::SegmentedControl::currentChanged, this, [this](int i) {
                settings_->codecPref = i;
                settings_->save();
                emit changed();
            });
            connect(fps, &QSlider::valueChanged, this, [this, fpsVal](int v) {
                settings_->fps = v;
                fpsVal->setText(QString::number(v));
                settings_->save();
            });
            connect(fps, &QSlider::sliderReleased, this, [this] { emit changed(); });
            connect(bitrate, &QComboBox::currentIndexChanged, this, [this, kbps](int i) {
                settings_->bitrate = kbps[i];
                settings_->save();
                emit changed();
            });
            connect(res, &QComboBox::currentIndexChanged, this,
                    [this, customRow, wSpin, hSpin](int i) {
                        customRow->setVisible(i == 4);
                        static const int heights[] = {0, 720, 1080, 1440};
                        if (i < 4)
                        {
                            settings_->width = 0;
                            settings_->height = heights[i];
                        }
                        else
                        {
                            settings_->width = wSpin->value();
                            settings_->height = hSpin->value();
                        }
                        settings_->save();
                        emit changed();
                    });
            connect(wSpin, &QSpinBox::valueChanged, this, [this, hSpin](int v) {
                settings_->width = v;
                settings_->height = hSpin->value();
                settings_->save();
            });
            connect(hSpin, &QSpinBox::valueChanged, this, [this, wSpin](int v) {
                settings_->width = wSpin->value();
                settings_->height = v;
                settings_->save();
            });
            connect(test, &QPushButton::clicked, this, &VideoSection::speedTestRequested);
        }

        // 缩放
        {
            auto *col = column();
            auto *card = new ui::Card(QStringLiteral("画面适配"));
            auto *seg = new ui::SegmentedControl({QStringLiteral("留边"), QStringLiteral("裁切"),
                                                  QStringLiteral("铺满"), QStringLiteral("按宽")});
            seg->setCurrentIndex(settings_->scaling);
            card->body()->addWidget(seg);
            card->body()->addWidget(muted(
                QStringLiteral("只影响本机显示，不改变服务端采集分辨率。\n"
                               "双击画面或按 F11 进全屏，全屏里按 Esc 退出（不会发给远端）。")));
            col->addWidget(card);

            connect(seg, &ui::SegmentedControl::currentChanged, this, [this](int i) {
                settings_->scaling = i;
                settings_->save();
                emit changed();
            });
        }

        finishPage();
    }

    void VideoSection::setRecommendation(const QString &text)
    {
        recommend_->setText(text);
    }
    void VideoSection::setMirror(bool on)
    {
        Q_UNUSED(on);
    }

    /** ── InputSection ───────────────────────────────────────────────────────── */
    InputSection::InputSection(ClientSettings *settings, QWidget *parent)
        : SectionPage(parent),
          settings_(settings)
    {
        addPageHeader(QStringLiteral("输入"),
                      QStringLiteral("这台电脑怎么被操作。默认就是鼠标键盘直接可用"));

        auto *col = column();

        auto *card = new ui::Card(QStringLiteral("远程控制"));
        auto *allow = new ui::Switch;
        allow->setChecked(settings_->allowControl);
        card->body()->addWidget(ui::row(
            QStringLiteral("允许对方操作这台电脑"),
            QStringLiteral("关闭后只传画面：鼠标、键盘、滚轮都不再注入，变成单向观看"), allow));
        card->body()->addWidget(muted(
            QStringLiteral("开着的时候不需要任何额外设置：\n"
                           "· 鼠标：指哪儿点哪儿，左右键和滚轮直接生效\n"
                           "· 键盘：物理键位传输，Ctrl+C、Alt+Tab、Shift+方向键这类组合键都成立\n"
                           "· 中文：输入法上屏的内容经剪贴板粘贴注入")));
        col->addWidget(card);

        connect(allow, &ui::Switch::toggled, this, [this](bool on) {
            settings_->allowControl = on;
            settings_->save();
            emit changed();  // 改了要重连才作用于服务端
        });

        auto *clipCard = new ui::Card(QStringLiteral("剪贴板"));
        auto *clipSwitch = new ui::Switch;
        clipSwitch->setChecked(settings_->syncClipboard);
        clipCard->body()->addWidget(
            ui::row(QStringLiteral("同步剪贴板"),
                    QStringLiteral("在电脑上复制、在这台机上粘贴（只同步文本，单次上限 512 KB）"),
                    clipSwitch));
        clipCard->body()->addWidget(
            muted(QStringLiteral("走独立通道（端口 +2），不通也不影响画面。\n"
                                 "开关改动在下次连接生效 —— 通道是握手完成后才建立的。")));
        col->addWidget(clipCard);

        connect(clipSwitch, &ui::Switch::toggled, this, [this](bool on) {
            settings_->syncClipboard = on;
            settings_->save();
            emit changed();
        });

        auto *note = new ui::Card(QStringLiteral("什么时候需要关掉"));
        note->body()->addWidget(
            muted(QStringLiteral("给别人看你屏幕、但不希望对方误操作时；\n"
                                 "切换后重新连接才生效 —— 输入能力是握手时协商的。")));
        col->addWidget(note);

        finishPage();
    }

    /** ── SystemSection ──────────────────────────────────────────────────────── */
    SystemSection::SystemSection(ClientSettings *settings, QWidget *parent)
        : SectionPage(parent),
          settings_(settings)
    {
        addPageHeader(QStringLiteral("系统"), QStringLiteral("启动行为、配对密钥与版本信息"));

        {
            auto *col = column();
            auto *card = new ui::Card(QStringLiteral("启动与连接"));
            auto *autoConnect = new ui::Switch;
            autoConnect->setChecked(settings_->autoConnect);
            card->body()->addWidget(ui::row(QStringLiteral("自动连接"),
                                            QStringLiteral("启动后连上次成功的地址"), autoConnect));

            auto *autoReconnect = new ui::Switch;
            autoReconnect->setChecked(settings_->autoReconnect);
            card->body()->addWidget(ui::row(
                QStringLiteral("断线自动重连"),
                QStringLiteral("网络闪断后自动重试（1/2/4/8 秒退避，最多 5 次）；主动断开不重连"),
                autoReconnect));
            col->addWidget(card);

            connect(autoReconnect, &ui::Switch::toggled, this, [this](bool on) {
                settings_->autoReconnect = on;
                settings_->save();
                emit changed();
            });

            connect(autoConnect, &ui::Switch::toggled, this, [this](bool on) {
                settings_->autoConnect = on;
                settings_->save();
                emit changed();
            });
        }

        {
            auto *col = column();
            auto *card = new ui::Card(QStringLiteral("配对密钥"));
            auto *psk = new QLineEdit(QString::fromUtf8(settings_->psk));
            psk->setReadOnly(true);
            psk->setMinimumHeight(44);
            card->body()->addWidget(psk);
            auto *rowBtns = new QWidget;
            auto *rh = new QHBoxLayout(rowBtns);
            rh->setContentsMargins(0, 0, 0, 0);
            rh->setSpacing(10);
            auto *gen = new QPushButton(QStringLiteral("重新生成"));
            gen->setObjectName(QStringLiteral("ghost"));
            auto *copy = new QPushButton(QStringLiteral("复制"));
            copy->setObjectName(QStringLiteral("ghost"));
            rh->addWidget(gen);
            rh->addWidget(copy);
            rh->addStretch(1);
            card->body()->addWidget(rowBtns);
            card->body()->addWidget(
                muted(QStringLiteral("生成后要把同一串写到电脑端：\n"
                                     "  ~/.config/tethrlink/psk   或   export TETHRLINK_PSK=…")));
            col->addWidget(card);

            connect(gen, &QPushButton::clicked, this, [this, psk] {
                QByteArray raw(32, '\0');
                for (int i = 0; i < 32; ++i)
                    raw[i] = char(QRandomGenerator::global()->bounded(256));
                settings_->psk = raw.toBase64();
                settings_->save();
                psk->setText(QString::fromUtf8(settings_->psk));
                emit pskGenerated(settings_->psk);
            });
            connect(copy, &QPushButton::clicked, this, [psk] {
                psk->selectAll();
                psk->copy();
                psk->deselect();
            });
        }

        {
            auto *col = column();
            auto *card = new ui::Card(QStringLiteral("关于"));
            card->body()->addWidget(
                muted(QStringLiteral("TethrLink Qt 客户端\n\n"
                                     "协议：TLHELO + TLX1(47B) → TLOK_/TLOK2_\n"
                                     "帧：len | iv12 | tag16 | AES-256-CTR + HMAC-16\n"
                                     "界面：qt-facilities PageBase（模式 1）")));
            col->addWidget(card);
        }

        finishPage();
    }

    void SystemSection::setServerInfo(const QString &text)
    {
        Q_UNUSED(text);
    }

    /** ── SessionSection ─────────────────────────────────────────────────────── */
    SessionSection::SessionSection(ClientSettings *settings, QWidget *parent)
        : SectionPage(parent),
          settings_(settings)
    {
        addPageHeader(QStringLiteral("会话"),
                      QStringLiteral("画面在独立的投屏窗口里，这里管连接、声音和电源"));

        auto *col = column();

        // 状态
        auto *statusCard = new ui::Card(QStringLiteral("连接状态"));
        state_ = new QLabel(QStringLiteral("未连接"));
        state_->setObjectName(QStringLiteral("h2"));
        target_ = muted(QStringLiteral("还没选过服务端"));
        stats_ = muted(QStringLiteral("—"));
        notice_ = muted(QString());
        notice_->setVisible(false);
        notice_->setStyleSheet("color:#B4560E;");  // 提醒用暖色，不当错误红
        statusCard->body()->addWidget(state_);
        statusCard->body()->addWidget(target_);
        statusCard->body()->addWidget(stats_);
        statusCard->body()->addWidget(notice_);
        col->addWidget(statusCard);

        // 操作
        auto *opCard = new ui::Card(QStringLiteral("操作"));
        auto *opRow = new QWidget;
        auto *opLay = new QHBoxLayout(opRow);
        opLay->setContentsMargins(0, 0, 0, 0);
        opLay->setSpacing(10);
        auto *viewerBtn = new QPushButton(QStringLiteral("打开投屏窗口"));
        viewerBtn->setObjectName(QStringLiteral("primary"));
        viewerBtn->setCursor(Qt::PointingHandCursor);
        viewerBtn->setMinimumHeight(40);
        opLay->addWidget(viewerBtn);
        opLay->addStretch(1);
        opCard->body()->addWidget(opRow);
        opCard->body()->addWidget(
            muted(QStringLiteral("投屏窗口就是普通窗口 —— 双击标题栏或按 Super+↑ 最大化，"
                                 "全屏交给桌面环境管。")));
        col->addWidget(opCard);

        // 远端快捷键
        // 这些组合在本机被窗口管理器/桌面抢走（Alt+Tab、Super 根本到不了应用），
        // 只能由客户端主动"合成"一次按键序列发给远端。
        auto *keyCard = new ui::Card(QStringLiteral("远端快捷键"));
        auto *keyRow = new QWidget;
        auto *keyLay = new QHBoxLayout(keyRow);
        keyLay->setContentsMargins(0, 0, 0, 0);
        keyLay->setSpacing(8);
        const struct
        {
            const char *label;
            int id;
        } kCombos[] = {
            {"Alt+Tab", 0}, {"Alt+F4", 1}, {"Super", 2}, {"Super+D", 3}, {"Ctrl+Alt+T", 4}};
        for (const auto &c : kCombos)
        {
            auto *b = new QPushButton(QString::fromUtf8(c.label));
            b->setObjectName(QStringLiteral("ghost"));
            b->setCursor(Qt::PointingHandCursor);
            b->setMinimumHeight(36);
            keyLay->addWidget(b);
            connect(b, &QPushButton::clicked, this, [this, id = c.id] { emit comboRequested(id); });
        }
        keyLay->addStretch(1);
        keyCard->body()->addWidget(keyRow);
        keyCard->body()->addWidget(muted(QStringLiteral(
            "在远端切换窗口/关窗口只能用这里 —— Alt+Tab、Super 会被本机桌面先吃掉。")));
        col->addWidget(keyCard);

        // 声音与电源
        auto *avCard = new ui::Card(QStringLiteral("声音与电源"));
        auto *avRow = new QWidget;
        auto *avLay = new QHBoxLayout(avRow);
        avLay->setContentsMargins(0, 0, 0, 0);
        avLay->setSpacing(10);
        audioBtn_ = new QPushButton(QStringLiteral("声音：仅本机"));
        audioBtn_->setObjectName(QStringLiteral("ghost"));
        audioBtn_->setCursor(Qt::PointingHandCursor);
        audioBtn_->setMinimumHeight(40);
        auto *power = new QPushButton(QStringLiteral("电源…"));
        power->setObjectName(QStringLiteral("ghost"));
        power->setCursor(Qt::PointingHandCursor);
        power->setMinimumHeight(40);
        avLay->addWidget(audioBtn_);
        avLay->addWidget(power);
        avLay->addStretch(1);
        avCard->body()->addWidget(avRow);
        col->addWidget(avCard);

        connect(viewerBtn, &QPushButton::clicked, this, &SessionSection::openViewerRequested);
        connect(audioBtn_, &QPushButton::clicked, this, [this] {
            audioRoute_ = audioRoute_ == 1 ? 0 : 1;
            setAudioRoute(audioRoute_);
            emit audioRouteChanged(audioRoute_);
        });
        connect(power, &QPushButton::clicked, this, [this] {
            QMessageBox box(this);
            box.setWindowTitle(QStringLiteral("电源"));
            box.setText(QStringLiteral("要对这台电脑执行哪个操作？"));
            auto *reboot = box.addButton(QStringLiteral("重启"), QMessageBox::DestructiveRole);
            auto *shutdown = box.addButton(QStringLiteral("关机"), QMessageBox::DestructiveRole);
            box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
            box.exec();
            if (box.clickedButton() == reboot)
                emit powerRequested(1);
            else if (box.clickedButton() == shutdown)
                emit powerRequested(2);
        });

        setAudioRoute(settings_->audioRoute);
        setState(QStringLiteral("未连接"), false);
        finishPage();
    }

    void SessionSection::setState(const QString &detail, bool connected)
    {
        if (!state_)
            return;
        state_->setText(detail);
        state_->setStyleSheet(connected ? "color:#00806C;" : "color:#15171B;");
        if (stats_ && !connected)
            stats_->setText(QStringLiteral("—"));
    }

    void SessionSection::setTarget(const QString &target)
    {
        if (target_)
            target_->setText(target);
    }

    void SessionSection::setStats(const QString &text)
    {
        if (stats_)
            stats_->setText(text);
    }

    void SessionSection::setNotice(const QString &text)
    {
        if (!notice_)
            return;
        notice_->setText(text);
        notice_->setVisible(!text.isEmpty());
    }

    void SessionSection::setAudioRoute(int route)
    {
        audioRoute_ = route;
        if (audioBtn_)
            audioBtn_->setText(route == 1 ? QStringLiteral("声音：仅本机") :
                                            QStringLiteral("声音：两端"));
    }

    /** ── DiagSection ────────────────────────────────────────────────────────── */
    DiagSection::DiagSection(QWidget *parent) : SectionPage(parent)
    {
        addPageHeader(QStringLiteral("诊断"),
                      QStringLiteral("实时指标与运行日志，排查卡顿先看这里"));

        {
            auto *col = column();
            auto *tiles = new QWidget;
            auto *th = new QHBoxLayout(tiles);
            th->setContentsMargins(0, 0, 0, 0);
            th->setSpacing(12);
            fps_ = new ui::StatTile(QStringLiteral("编码帧率"), QStringLiteral("fps"));
            mbps_ = new ui::StatTile(QStringLiteral("实时码率"), QStringLiteral("Mbps"));
            rtt_ = new ui::StatTile(QStringLiteral("源帧"), QStringLiteral("fps"));
            drop_ = new ui::StatTile(QStringLiteral("丢帧"), QStringLiteral("帧"));
            for (auto *t : {fps_, mbps_, rtt_, drop_})
                th->addWidget(t);
            col->addWidget(tiles);

            inputCount_ = muted(QStringLiteral("本机输入：指针 0 · 按键 0"));
            col->addWidget(inputCount_);

            auto *card = new ui::Card(QStringLiteral("链路"));
            card->body()->addWidget(
                muted(QStringLiteral("数据来自服务端每秒发出的 UDP 统计（8766）。\n"
                                     "「源帧」明显低于编码帧率说明瓶颈在采集/合成，不在网络。")));
            col->addWidget(card);
        }

        {
            auto *col = column();
            auto *logCard = new ui::Card(QStringLiteral("运行日志"));
            log_ = new QPlainTextEdit;
            log_->setObjectName(QStringLiteral("log"));
            log_->setReadOnly(true);
            log_->setMaximumBlockCount(2000);
            log_->setMinimumHeight(360);
            logCard->body()->addWidget(log_);
            col->addWidget(logCard);
        }

        finishPage();
    }

    void DiagSection::updateStats(const StreamStats &st)
    {
        fps_->setValue(QString::number(st.fps));
        mbps_->setValue(QString::number(double(st.mbps), 'f', 1));
        rtt_->setValue(QString::number(st.srcFps));
        drop_->setValue(QString::number(st.drop));
    }

    void DiagSection::setInputCounts(qint64 pointer, qint64 keys)
    {
        if (!inputCount_)
            return;
        inputCount_->setText(
            QStringLiteral("本机输入：指针 %1 · 按键 %2（点了没反应就看这里涨不涨）")
                .arg(pointer)
                .arg(keys));
    }

    void DiagSection::appendLog(const QString &line)
    {
        log_->appendPlainText(line);
    }
}  // namespace tl
