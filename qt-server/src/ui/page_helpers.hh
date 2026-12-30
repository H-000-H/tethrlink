#pragma once

#include "mainwindow.hh"
#include "ui/server_theme.hh"
#include "ui/server_widgets.hh"

#include <QFrame>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QHostInfo>
#include <QLabel>
#include <QList>
#include <QNetworkInterface>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QString>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>

namespace tl::ui_detail
{

    inline constexpr int kLogKeep = 3000;

    /**
     * AdwClamp / Android widthIn(max=...) 居中列：
     * 左右留白 32px（对齐 Android `padding(horizontal = 32.dp)`），内容上限 760px。
     */
    class ClampColumn : public QWidget
    {
    public:
        explicit ClampColumn(QWidget *content, QWidget *parent = nullptr)
            : QWidget(parent),
              content_(content)
        {
            setAttribute(Qt::WA_StyledBackground, false);
            auto *h = new QHBoxLayout(this);
            h->setContentsMargins(0, 0, 0, 0);
            h->setSpacing(0);
            h->addStretch(1);
            h->addWidget(content);
            h->addStretch(1);
            content_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
        }

    protected:
        void resizeEvent(QResizeEvent *e) override
        {
            QWidget::resizeEvent(e);
            const int avail = width() - 64;
            content_->setFixedWidth(std::clamp(avail, 320, 760));
        }

    private:
        QWidget *content_;
    };

    inline QWidget *scrollWrap(QWidget *content)
    {
        content->setObjectName(QStringLiteral("pageContent"));

        auto *host = new QWidget;
        host->setObjectName(QStringLiteral("pageHost"));
        auto *v = new QVBoxLayout(host);
        v->setContentsMargins(0, 24, 0, 28);
        v->setSpacing(0);
        v->addWidget(new ClampColumn(content, host), 1);

        auto *area = new QScrollArea;
        area->setWidgetResizable(true);
        area->setFrameShape(QFrame::NoFrame);
        area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        area->setWidget(host);
        return area;
    }

    /** 页内大标题区（Android 28sp 大标题 + 说明，右侧可挂状态胶囊） */
    inline QWidget *pageHeader(const QString &title, const QString &desc,
                               QWidget *trailing = nullptr)
    {
        auto *w = new QWidget;
        auto *h = new QHBoxLayout(w);
        h->setContentsMargins(4, 0, 4, 20);
        h->setSpacing(12);

        auto *tv = new QVBoxLayout;
        tv->setContentsMargins(0, 0, 0, 0);
        tv->setSpacing(4);
        auto *t = new QLabel(title, w);
        t->setObjectName(QStringLiteral("pageTitle"));
        auto *d = new QLabel(desc, w);
        d->setObjectName(QStringLiteral("pageDesc"));
        d->setWordWrap(true);
        tv->addWidget(t);
        tv->addWidget(d);

        h->addLayout(tv, 1);
        if (trailing)
            h->addWidget(trailing, 0, Qt::AlignVCenter);
        return w;
    }

    inline QWidget *hintBox(const QString &text, ui::Icon icon = ui::Icon::Check)
    {
        auto *f = new QFrame;
        f->setObjectName(QStringLiteral("hintBox"));
        f->setAttribute(Qt::WA_StyledBackground, true);
        auto *h = new QHBoxLayout(f);
        h->setContentsMargins(16, 12, 16, 12);
        h->setSpacing(10);

        auto *ic = new QLabel(f);
        ic->setFixedSize(16, 16);
        ic->setPixmap(ui::iconPixmap(icon, 16, sui::pal().accent, 1.7));
        h->addWidget(ic, 0, Qt::AlignTop);

        auto *t = new QLabel(text, f);
        t->setObjectName(QStringLiteral("muted"));
        t->setWordWrap(true);
        h->addWidget(t, 1);
        return f;
    }

    /**
     * 全宽滑块行：上排标题+副标题在左、数值在右；滑块铺满整行下方。
     * 不再挤成左侧窄标题 + 右侧 200px 短滑块。
     */
    inline QWidget *sliderRow(const QString &title, const QString &sub, QSlider *slider,
                              QLabel *value, const QString &unit)
    {
        auto *w = new QWidget;
        w->setAttribute(Qt::WA_StyledBackground, false);
        auto *v = new QVBoxLayout(w);
        v->setContentsMargins(16, 12, 16, 14);
        v->setSpacing(10);

        auto *top = new QHBoxLayout;
        top->setContentsMargins(0, 0, 0, 0);
        top->setSpacing(8);

        auto *textHost = new QWidget;
        auto *text = new QVBoxLayout(textHost);
        text->setContentsMargins(0, 0, 0, 0);
        text->setSpacing(3);
        auto *t = new QLabel(title, textHost);
        t->setObjectName(QStringLiteral("h3"));
        text->addWidget(t);
        if (!sub.isEmpty())
        {
            auto *s2 = new QLabel(sub, textHost);
            s2->setObjectName(QStringLiteral("muted"));
            text->addWidget(s2);
        }
        top->addWidget(textHost, 1);

        value->setObjectName(QStringLiteral("mono"));
        value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        value->setMinimumWidth(28);
        top->addWidget(value, 0, Qt::AlignVCenter);
        if (!unit.isEmpty())
        {
            auto *u = new QLabel(unit, w);
            u->setObjectName(QStringLiteral("caption"));
            top->addWidget(u, 0, Qt::AlignVCenter);
        }

        slider->setMinimumWidth(0);
        slider->setMaximumWidth(QWIDGETSIZE_MAX);
        v->addLayout(top);
        v->addWidget(slider);
        return w;
    }

    /** 插入一行分隔线（供自定义内容手动对齐 Group::addRow 的分隔线样式） */
    inline QWidget *rowDivider(int leftInset = 16)
    {
        auto *host = new QWidget;
        auto *h = new QHBoxLayout(host);
        h->setContentsMargins(leftInset, 0, 0, 0);
        h->setSpacing(0);
        auto *line = new QFrame;
        line->setObjectName(QStringLiteral("sep"));
        line->setFixedHeight(1);
        h->addWidget(line);
        return host;
    }

    /**
     * 构造配对二维码 URI：
     *   tethrlink://pair?psk=<psk>&name=<主机名>&host=<首选IP>&port=<端口>&mode=<tail|wifi>
     * 100% 向后兼容只读 psk= 的旧客户端；新版 Android 扫码可直接预填整条设备登记记录。
     */
    inline QString pairingUri(const QString &psk, int port = 0)
    {
        QString uri = QStringLiteral("tethrlink://pair?psk=")
                    + QString::fromLatin1(QUrl::toPercentEncoding(psk));
        const QString hostName = QHostInfo::localHostName().trimmed();
        if (!hostName.isEmpty())
        {
            uri +=
                QStringLiteral("&name=") + QString::fromLatin1(QUrl::toPercentEncoding(hostName));
        }
        if (port > 0 && port <= 65535)
            uri += QStringLiteral("&port=") + QString::number(port);

        auto isContainerBridge = [](const QString &name) -> bool {
            const QString n = name.toLower();
            return n.startsWith(QStringLiteral("docker")) || n.startsWith(QStringLiteral("podman"))
                || n.startsWith(QStringLiteral("veth")) || n.startsWith(QStringLiteral("br-"))
                || n.startsWith(QStringLiteral("virbr")) || n.startsWith(QStringLiteral("vmnet"))
                || n.startsWith(QStringLiteral("cni")) || n.startsWith(QStringLiteral("flannel"))
                || n.startsWith(QStringLiteral("kube"));
        };
        auto isVpnOverlayIface = [&](const QNetworkInterface &iface) -> bool {
            const QString n = iface.name().toLower();
            const QString h = iface.humanReadableName().toLower();
            if (isContainerBridge(n) || n.startsWith(QStringLiteral("eth")))
                return false;
            for (const char *pfx : {"tun", "tap", "utun", "tailscale", "wg", "zt", "et", "easytier",
                                    "netbird", "nebula", "ham", "vpn", "ppp"})
            {
                if (n.startsWith(QLatin1String(pfx)))
                    return true;
            }
            return h.contains(QStringLiteral("easytier")) || h.contains(QStringLiteral("tailscale"))
                || h.contains(QStringLiteral("zerotier")) || h.contains(QStringLiteral("wireguard"))
                || h.contains(QStringLiteral("wintun")) || h.contains(QStringLiteral("netbird"));
        };

        QString vpnIp;
        QString lanIp;
        for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces())
        {
            if (!(iface.flags() & QNetworkInterface::IsUp)
                || !(iface.flags() & QNetworkInterface::IsRunning)
                || (iface.flags() & QNetworkInterface::IsLoopBack))
            {
                continue;
            }
            if (isContainerBridge(iface.name()))
                continue;
            const bool vpnIface = isVpnOverlayIface(iface);
            for (const QNetworkAddressEntry &entry : iface.addressEntries())
            {
                const QHostAddress addr = entry.ip();
                if (addr.protocol() != QAbstractSocket::IPv4Protocol)
                    continue;
                const quint32 ip4 = addr.toIPv4Address();
                const quint8 b0 = static_cast<quint8>((ip4 >> 24) & 0xFF);
                const quint8 b1 = static_cast<quint8>((ip4 >> 16) & 0xFF);
                if (b0 == 127 || (b0 == 169 && b1 == 254))
                    continue;
                if (vpnIface || (b0 == 100 && b1 >= 64 && b1 <= 127))
                {
                    if (vpnIp.isEmpty())
                        vpnIp = addr.toString();
                }
                else if (lanIp.isEmpty())
                {
                    lanIp = addr.toString();
                }
            }
        }
        const QString chosenIp = !vpnIp.isEmpty() ? vpnIp : lanIp;
        const QString chosenMode =
            !vpnIp.isEmpty() ? QStringLiteral("tail") : QStringLiteral("wifi");
        if (!chosenIp.isEmpty())
        {
            uri +=
                QStringLiteral("&host=") + QString::fromLatin1(QUrl::toPercentEncoding(chosenIp));
            uri += QStringLiteral("&mode=") + chosenMode;
        }
        return uri;
    }

    inline QLabel *muted(const QString &text)
    {
        auto *l = new QLabel(text);
        l->setObjectName(QStringLiteral("muted"));
        l->setWordWrap(true);
        return l;
    }

}  // namespace tl::ui_detail
