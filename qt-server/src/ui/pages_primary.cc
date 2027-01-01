#include "mainwindow.hh"

#include "autostart.hh"
#include "core/control.hh"
#include "ui/page_helpers.hh"
#include "ui/server_theme.hh"
#include "ui/server_widgets.hh"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSlider>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace tl
{
    namespace
    {
        constexpr int kSectionGap = 20;

        QFrame *makeHero()
        {
            auto *f = new QFrame;
            f->setObjectName(QStringLiteral("heroBox"));
            f->setAttribute(Qt::WA_StyledBackground, true);
            return f;
        }
    }  // namespace

    void ServerWindow::buildOverviewPage()
    {
        auto *content = new QWidget;
        auto *v = new QVBoxLayout(content);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(kSectionGap);

        v->addWidget(ui_detail::pageHeader(
            QStringLiteral("概览"), QStringLiteral("把本机屏幕投给平板或另一台电脑")));

        // ── 状态卡（对齐 Android StatusCard：标题 + 右上状态胶囊 + 说明 + 按钮组）──
        auto *hero = makeHero();
        auto *hv = new QVBoxLayout(hero);
        hv->setContentsMargins(20, 20, 20, 20);
        hv->setSpacing(0);

        auto *titleRow = new QHBoxLayout;
        titleRow->setContentsMargins(0, 0, 0, 0);
        titleRow->setSpacing(10);
        stateLabel_ = new QLabel(QStringLiteral("未启动"), hero);
        stateLabel_->setObjectName(QStringLiteral("heroTitle"));
        chip_ = new ui::Chip(QStringLiteral("未启动"), ui::Chip::Tone::Neutral, hero);
        titleRow->addWidget(stateLabel_, 1);
        titleRow->addWidget(chip_, 0, Qt::AlignVCenter);
        hv->addLayout(titleRow);

        auto *detailMargin = new QHBoxLayout;
        detailMargin->setContentsMargins(0, 7, 0, 0);
        detailLabel_ = new QLabel(
            QStringLiteral("点下面的按钮开始广播，平板或 Qt 客户端即可连接"), hero);
        detailLabel_->setObjectName(QStringLiteral("heroDetail"));
        detailLabel_->setWordWrap(true);
        detailMargin->addWidget(detailLabel_);
        hv->addLayout(detailMargin);

        toggle_ = new QPushButton(QStringLiteral("启动服务"), hero);
        toggle_->setObjectName(QStringLiteral("primary"));
        toggle_->setCursor(Qt::PointingHandCursor);
        connect(toggle_, &QPushButton::clicked, this, &ServerWindow::toggleService);

        auto *toPair = new QPushButton(QStringLiteral("去配对"), hero);
        toPair->setObjectName(QStringLiteral("ghost"));
        toPair->setCursor(Qt::PointingHandCursor);
        connect(toPair, &QPushButton::clicked, this, [this] { switchSection(3); });

        auto *toLog = new QPushButton(QStringLiteral("查看日志"), hero);
        toLog->setObjectName(QStringLiteral("quiet"));
        toLog->setCursor(Qt::PointingHandCursor);
        connect(toLog, &QPushButton::clicked, this, [this] { switchSection(4); });

        auto *actions = new QHBoxLayout;
        actions->setContentsMargins(0, 16, 0, 0);
        actions->setSpacing(10);
        actions->addWidget(toggle_);
        actions->addWidget(toPair);
        actions->addWidget(toLog);
        actions->addStretch(1);
        hv->addLayout(actions);
        v->addWidget(hero);

        // ── 指标行 ───────────────────────────────────────────────────────────
        auto *tiles = new QWidget;
        auto *th = new QHBoxLayout(tiles);
        th->setContentsMargins(0, 0, 0, 0);
        th->setSpacing(10);
        tileFps_ = new ui::StatTile(QStringLiteral("帧率"), QStringLiteral("fps"));
        tileRes_ = new ui::StatTile(QStringLiteral("分辨率"));
        tileInput_ = new ui::StatTile(QStringLiteral("输入"));
        tilePort_ = new ui::StatTile(QStringLiteral("端口"));
        for (auto *t : {tileFps_, tileRes_, tileInput_, tilePort_})
            th->addWidget(t, 1);
        v->addWidget(tiles);

        // ── 连接方式（TethGroup：标题在卡上方、说明在卡下方）────────────────────
        auto *how = new ui::Group(
            QStringLiteral("连接方式"),
            QStringLiteral("首次使用建议到「配对」页扫码，密钥和地址会自动写入平板，不用手抄。"));
        auto *howBtn = new QPushButton(QStringLiteral("去配对"), how);
        howBtn->setObjectName(QStringLiteral("ghost"));
        howBtn->setCursor(Qt::PointingHandCursor);
        connect(howBtn, &QPushButton::clicked, this, [this] { switchSection(3); });

        how->addRow(new ui::ActionRow(
            QStringLiteral("平板连接"),
            QStringLiteral("装 Android 客户端，开 USB 网络共享后自动发现，也可以扫码连接。"),
            new ui::Chip(QStringLiteral("推荐"), ui::Chip::Tone::Accent)));
        how->addRow(new ui::ActionRow(
            QStringLiteral("电脑互连"), QStringLiteral("用 TethrLink Desktop 填同一端口与密钥连接。"),
            nullptr));
        how->addRow(new ui::ActionRow(QStringLiteral("扫码配对"),
                                      QStringLiteral("密钥与首选 IP 打包在一个二维码里。"), howBtn));
        v->addWidget(how);

        // ── 软件更新（可见 UI；启动时也会自动检查/升级）─────────────────────
        auto *upd = new ui::Group(
            QStringLiteral("软件更新"),
            QStringLiteral("启动后自动检查 GitHub 最新版本，发现新版本会提示你选择是否更新；不更新/跳过此版本都不会自动下载覆盖。"));
#ifndef TETHRLINK_VERSION
#define TETHRLINK_VERSION "0.0.0"
#endif
        updateBtn_ = new QPushButton(QStringLiteral("检查更新"), upd);
        updateBtn_->setObjectName(QStringLiteral("ghost"));
        updateBtn_->setCursor(Qt::PointingHandCursor);
        updateRow_ = new ui::ActionRow(
            QStringLiteral("检查更新"),
            QStringLiteral("当前版本 v%1 · 自动检查，更新前由你确认").arg(QStringLiteral(TETHRLINK_VERSION)),
            updateBtn_);
        upd->addRow(updateRow_);
        v->addWidget(upd);
        connect(updateBtn_, &QPushButton::clicked, this, [this] { emit checkUpdateRequested(); });

        // ── 开机自启动（登录后自动启动；锁屏期间保持运行并能输入锁屏密码）──────
        auto *autoGrp = new ui::Group(
            QStringLiteral("开机自启动"),
            QStringLiteral("登录桌面后自动启动服务端；锁屏时服务不退出，可远程输入锁屏密码解锁。"));
        autostartSwitch_ = new ui::Switch(autoGrp);
        autostartSwitch_->setChecked(autostart::isEnabled());
        autostartRow_ = new ui::ActionRow(
            QStringLiteral("开机自启动（锁屏可运行）"),
            autostart::statusText(),
            autostartSwitch_);
        autoGrp->addRow(autostartRow_);
        v->addWidget(autoGrp);
        connect(autostartSwitch_, &QAbstractButton::toggled, this, [this](bool on) {
            if (autostartUpdating_)
                return;
            QString err;
            const bool ok = on ? autostart::enable(&err) : autostart::disable(&err);
            autostartUpdating_ = true;
            autostartSwitch_->setChecked(ok ? on : autostart::isEnabled());
            autostartUpdating_ = false;
            if (!ok && autostartRow_)
                autostartRow_->setSubtitle(QStringLiteral("设置失败：") + err);
            else
                refreshAutostartUi();
        });
        v->addStretch(1);

        stack_->addWidget(ui_detail::scrollWrap(content));
    }

    void ServerWindow::setUpdaterBusy(bool busy)
    {
        if (!updateBtn_)
            return;
        updateBtn_->setEnabled(!busy);
        updateBtn_->setText(busy ? QStringLiteral("检查中…") : QStringLiteral("检查更新"));
    }

    void ServerWindow::setUpdateStatus(const QString &text)
    {
        if (updateRow_ && !text.isEmpty())
            updateRow_->setSubtitle(text);
    }

    void ServerWindow::refreshAutostartUi()
    {
        if (!autostartRow_ || !autostartSwitch_)
            return;
        const bool on = autostart::isEnabled();
        autostartUpdating_ = true;
        autostartSwitch_->setChecked(on);
        autostartUpdating_ = false;
        autostartRow_->setSubtitle(autostart::statusText());
    }

    void ServerWindow::buildVideoPage()
    {
        auto *content = new QWidget;
        auto *v = new QVBoxLayout(content);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(kSectionGap);

        v->addWidget(ui_detail::pageHeader(
            QStringLiteral("画面"), QStringLiteral("编码方式、帧率与码率上限，改动即时生效")));

        auto *codec = new ui::Group(
            QStringLiteral("编码"),
            QStringLiteral("编码由服务端进程内 C++ 管线执行；本机不支持的编码会自动回落到 H.264。"));
        codecSel_ = new ui::SelectBox;
        codecSel_->addItems({QStringLiteral("自动"), QStringLiteral("H.264"), QStringLiteral("JPEG"),
                             QStringLiteral("H.265"), QStringLiteral("AV1")});
        codec->addRow(new ui::ActionRow(QStringLiteral("编码方式"), QString(), codecSel_));
        v->addWidget(codec);

        auto *quality = new ui::Group(QStringLiteral("画质"),
                                      QStringLiteral("客户端请求的值会被这里设置的上限截断。"));
        fpsSlider_ = new QSlider(Qt::Horizontal);
        fpsSlider_->setRange(15, 120);
        fpsSlider_->setValue(60);
        fpsValue_ = new QLabel(QStringLiteral("60"));
        quality->addRow(ui_detail::sliderRow(QStringLiteral("帧率上限"),
                                             QStringLiteral("限制每秒最大推流帧数"), fpsSlider_,
                                             fpsValue_, QStringLiteral("fps")));

        qualitySlider_ = new QSlider(Qt::Horizontal);
        qualitySlider_->setRange(40, 100);
        qualitySlider_->setValue(90);
        qualityValue_ = new QLabel(QStringLiteral("90"));
        quality->addRow(ui_detail::sliderRow(QStringLiteral("JPEG 质量"),
                                             QStringLiteral("仅 JPEG 编码使用，下次连接生效"),
                                             qualitySlider_, qualityValue_, QStringLiteral("%")));
        v->addWidget(quality);

        auto *output = new ui::Group(QStringLiteral("输出"));
        bitrate_ = new ui::SelectBox;
        bitrate_->addItems({QStringLiteral("自动"), QStringLiteral("3 Mbps"), QStringLiteral("6 Mbps"),
                            QStringLiteral("10 Mbps"), QStringLiteral("16 Mbps"),
                            QStringLiteral("20 Mbps"), QStringLiteral("30 Mbps"),
                            QStringLiteral("45 Mbps")});
        output->addRow(new ui::ActionRow(QStringLiteral("码率上限"),
                                         QStringLiteral("自动 = 交给链路自适应"), bitrate_));

        res_ = new ui::SelectBox;
        res_->addItems({QStringLiteral("自动"), QStringLiteral("720 高"), QStringLiteral("1080 高"),
                        QStringLiteral("1440 高")});
        res_->setToolTip(QStringLiteral("采集画面的高度（像素），宽度由平板比例推出"));
        output->addRow(new ui::ActionRow(QStringLiteral("采集高度"),
                                         QStringLiteral("宽度随平板比例走，换设备不用改"), res_));
        v->addWidget(output);
        v->addStretch(1);

        connect(codecSel_, &ui::SelectBox::currentIndexChanged, this, [this](int i) {
            static const int codecs[] = {0, 1, 2, 3, 4};
            control_->apply({{"codec", codecs[i]}});
        });
        connect(fpsSlider_, &QSlider::valueChanged, this, [this](int val) {
            fpsValue_->setText(QString::number(val));
            control_->apply({{"fps", val}});
        });
        connect(qualitySlider_, &QSlider::valueChanged, this, [this](int val) {
            qualityValue_->setText(QString::number(val));
            control_->apply({{"quality", val}});
        });
        connect(bitrate_, &ui::SelectBox::currentIndexChanged, this, [this](int i) {
            static const int kbps[] = {0, 3000, 6000, 10000, 16000, 20000, 30000, 45000};
            control_->apply({{"bitrate", kbps[i]}});
        });
        connect(res_, &ui::SelectBox::currentIndexChanged, this, [this](int i) {
            static const int heights[] = {0, 720, 1080, 1440};
            control_->apply({{"width", 0}, {"height", heights[i]}});
        });
        stack_->addWidget(ui_detail::scrollWrap(content));
    }

}  // namespace tl
