#include "core/session.hh"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMediaDevices>
#include <QRandomGenerator>
#include <QtEndian>
#include <cmath>

namespace tl
{
    namespace
    {
        QByteArray randomBytes(int n)
        {
            QByteArray out(n, '\0');
            for (int i = 0; i < n; ++i)
                out[i] = char(QRandomGenerator::global()->bounded(256));
            return out;
        }

        QByteArray identityPayload()
        {
            QByteArray tag(proto::kClientTag);
            tag = tag.left(proto::kTagLen);
            tag.append(QByteArray(proto::kTagLen - tag.size(), '\0'));
            QByteArray ver(proto::kClientVersion);
            ver = ver.left(proto::kVersionLen);
            ver.append(QByteArray(proto::kVersionLen - ver.size(), '\0'));
            return tag + ver;
        }
    }  // namespace

    Session::Session(QObject *parent) : QObject(parent)
    {
        extTimer_.setSingleShot(true);
        connect(&extTimer_, &QTimer::timeout, this, [this] {
            if (sock_.state() != QAbstractSocket::ConnectedState)
                return;
            // 必须与 hello 分两次写：服务端第一条 recv 的缓冲是 94 字节，
            // 挤在一起会被整块吞掉，扩展块永远读不到 → TLREJ_
            sock_.write(proto::buildExtension({opt_.caps, opt_.fps, opt_.mirror, opt_.bitrateKbps,
                                               opt_.width, opt_.height, opt_.codecPref,
                                               clientNonce_, opt_.connect}));
            sock_.flush();
            emit logLine(QStringLiteral("扩展块已发送（cap_len=79，tag=%1）")
                             .arg(QString::fromLatin1(proto::kClientTag)));
        });

        connect(&sock_, &QTcpSocket::connected, this, &Session::onConnected);
        connect(&sock_, &QTcpSocket::readyRead, this, &Session::onReadyRead);
        connect(&sock_, &QTcpSocket::errorOccurred, this, &Session::onSocketError);

        heartbeat_.setInterval(10'000);
        connect(&heartbeat_, &QTimer::timeout, this, [this] {
            if (state_ == State::Streaming)
                sendInput(proto::Identity, identityPayload());
        });

        clipboard_ = std::make_unique<ClipboardSync>(this);
        connect(clipboard_.get(), &ClipboardSync::logLine, this, &Session::logLine);

        // UDP 直连：帧从这里进来时，TCP 那条流只当备用（服务端仍在往里
        // 写，客户端只是不再读它来喂解码器 —— 见 onUdpFrame 的注释）。
        udp_ = std::make_unique<UdpTransport>(this);
        connect(udp_.get(), &UdpTransport::logLine, this, &Session::logLine);
        connect(udp_.get(), &UdpTransport::frameReady, this, &Session::onUdpFrame);
        connect(udp_.get(), &UdpTransport::lost, this, [this] {
            // UDP 断了就退回 TCP：服务端同一时间只往一处写，所以这个
            // 回调目前是"彻底断开"的同义词，不是"切换回 TCP"。
            emit logLine(QStringLiteral("UDP 链路静默超时，会话中断"));
            setState(State::Error, QStringLiteral("UDP 链路已断"));
        });

        statsSock_.bind(QHostAddress::AnyIPv4, 8766,
                        QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint);
        connect(&statsSock_, &QUdpSocket::readyRead, this, [this] {
            while (statsSock_.hasPendingDatagrams())
            {
                QByteArray buf(int(statsSock_.pendingDatagramSize()), '\0');
                statsSock_.readDatagram(buf.data(), buf.size());
                const auto doc = QJsonDocument::fromJson(buf);
                if (!doc.isObject())
                    continue;
                const auto o = doc.object();
                if (o.value("app").toString() != QStringLiteral("TLSTAT"))
                    continue;
                StreamStats st;
                st.fps = o.value("fps").toInt();
                st.mbps = float(o.value("mbps").toDouble());
                st.kbps = o.value("kbps").toInt();
                st.srcFps = o.value("src").toInt();
                st.cong = o.value("cong").toInt();
                st.drop = o.value("drop").toInt();
                st.peakMs = float(o.value("peakms").toDouble());
                st.wide = o.value("wide").toInt();
                emit statsUpdated(st);
            }
        });
    }

    Session::~Session()
    {
        stop();
    }

    void Session::setState(State s, const QString &detail)
    {
        state_ = s;
        emit stateChanged(s, detail);
        if (!detail.isEmpty())
            emit logLine(detail);
    }

    void Session::start(const SessionOptions &opt)
    {
        stop();
        opt_ = opt;
        rx_.clear();
        handshake_.clear();
        streamSize_ = {};
        codec_ = 0;

        if (opt_.deviceName.isEmpty())
            opt_.deviceName = QStringLiteral("Qt-Client");
        clientNonce_ = randomBytes(proto::kNonceLen);

        setState(State::Connecting, QStringLiteral("连接 %1:%2 …").arg(opt_.host).arg(opt_.port));
        sock_.connectToHost(opt_.host, opt_.port);
    }

    void Session::stop()
    {
        heartbeat_.stop();
        extTimer_.stop();
        if (sock_.state() != QAbstractSocket::UnconnectedState)
            sock_.abort();
        if (audioSock_.state() != QAbstractSocket::UnconnectedState)
            audioSock_.abort();
        // 剪贴板随会话一起收：断开后还把本地剪贴板往一个死连接推没有意义
        if (clipboard_)
            clipboard_->stop();
        // UDP 要先停：它一停就不再往上层丢帧，避免 stop() 之后还摸到
        // 已经 reset 的 verifier_。
        if (udp_)
            udp_->stop();
        if (audioSink_)
        {
            audioSink_->stop();
            audioSink_.reset();
            audioDev_ = nullptr;
        }
        cryptor_.reset();
        verifier_.reset();
        audioVerifier_.reset();
        udpOpen_ = false;
        if (state_ != State::Idle)
            setState(State::Idle, QStringLiteral("已断开"));
    }

    void Session::onConnected()
    {
        QByteArray devId(16, '\0');
        for (int i = 0; i < 16; ++i)
            devId[i] = char(QRandomGenerator::global()->bounded(256));

        sock_.write(
            proto::buildHello({devId, opt_.screen.width(), opt_.screen.height(), opt_.deviceName}));
        sock_.flush();
        setState(State::Handshaking, QStringLiteral("握手：已发送 TLHELO (%1×%2)")
                                         .arg(opt_.screen.width())
                                         .arg(opt_.screen.height()));
        extTimer_.start(120);
    }

    void Session::onSocketError()
    {
        if (state_ == State::Idle)
            return;
        // 主动 abort（例如"要求仅 UDP 但打洞失败"）并不是网络出错，
        // 不该让 Qt 的原始错误串盖掉我们刚给出的、说得清原因的那句。
        if (state_ == State::Error)
            return;
        setState(State::Error, QStringLiteral("连接错误：%1").arg(sock_.errorString()));
    }

    void Session::onReadyRead()
    {
        const QByteArray chunk = sock_.readAll();
        if (chunk.isEmpty())
            return;

        if (state_ != State::Streaming)
        {
            // 用 handshake_ 而不是 chunk：parseReply 会把应答头和坐标行
            // 就地摘掉，多出来的字节（首帧）就留在 handshake_ 里。用
            // chunk 会把这些字节漏掉。
            handshake_ += chunk;
            QByteArray magic;
            auto reply = proto::parseReply(handshake_, &magic);
            if (!reply)
            {
                if (handshake_.size() >= 6 && magic == QByteArray(proto::kBusy))
                {
                    setState(State::Error,
                             QStringLiteral("服务端忙（TLBUSY）：上一次会话还没收尾"));
                    sock_.abort();
                }
                else if (handshake_.size() >= 6 && magic == QByteArray(proto::kReject))
                {
                    setState(State::Error,
                             QStringLiteral("被拒绝（TLREJ_）：身份 tag/version 与服务端不一致"));
                    sock_.abort();
                }
                return;
            }

            // 应答尾部回显的 connect 必须和我们发出去的一致：不一致说明
            // 应答者不是广播里那台机器（中间人 / 连错机器），直接失败。
            if (reply->serverConnect != opt_.connect)
            {
                setState(State::Error,
                         QStringLiteral("connect 校验失败：应答方不是广播里的那台机器"));
                sock_.abort();
                return;
            }

            streamSize_ = QSize(reply->width, reply->height);
            codec_ = reply->codec;

            auto keys = crypto::derive(opt_.psk, clientNonce_, reply->serverNonce);
            keys_ = keys;  // UDP 那条路要自己封包，得留一份
            verifier_ = std::make_unique<crypto::Verifier>(keys);
            cryptor_ = std::make_unique<crypto::Cryptor>(keys);

            setState(State::Streaming,
                     QStringLiteral("已连接：%1×%2，%3%4")
                         .arg(streamSize_.width())
                         .arg(streamSize_.height())
                         .arg(codec_ == proto::kCodecH264 ? "H.264" :
                              codec_ == proto::kCodecH265 ? "H.265" :
                              codec_ == proto::kCodecAv1  ? "AV1" :
                                                            "JPEG")
                         .arg(reply->inputNegotiated ? QStringLiteral("，输入已协商") :
                                                       QStringLiteral("，仅视频")));

            // 音频通道：独立端口，失败不影响视频
            const quint16 audioPort = quint16(opt_.port + 3);
            audioNonce_ = randomBytes(16);
            audioSock_.abort();
            audioSock_.connectToHost(opt_.host, audioPort);
            connect(&audioSock_, &QTcpSocket::connected, this, [this] {
                audioSock_.write(QByteArray("TLAU1", 4) + audioNonce_);
                audioSock_.flush();
            });
            connect(&audioSock_, &QTcpSocket::readyRead, this, [this] {
                audioRx_ += audioSock_.readAll();
                if (!audioVerifier_)
                {
                    if (audioRx_.size() < 16)
                        return;
                    QByteArray nonce = audioRx_.left(16);
                    audioRx_.remove(0, 16);
                    auto keys = crypto::derive(opt_.psk, audioNonce_, nonce);
                    audioVerifier_ = std::make_unique<crypto::Verifier>(keys);

                    QAudioFormat fmt;
                    fmt.setSampleRate(48000);
                    fmt.setChannelCount(2);
                    fmt.setSampleFormat(QAudioFormat::Int16);
                    const QAudioDevice dev = QMediaDevices::defaultAudioOutput();
                    if (!dev.isNull())
                    {
                        audioSink_ = std::make_unique<QAudioSink>(dev, fmt);
                        audioDev_ = audioSink_->start();
                    }
                }
                while (audioRx_.size() >= 4)
                {
                    const quint32 len = qFromBigEndian<quint32>(
                        reinterpret_cast<const uchar *>(audioRx_.constData()));
                    if (audioRx_.size() < int(4 + len))
                        break;
                    QByteArray body = audioRx_.mid(4, int(len));
                    audioRx_.remove(0, int(4 + len));
                    if (body.size() < crypto::kIvLen + crypto::kTagLen) [[unlikely]]
                        continue;
                    QByteArray pcm;
                    if (audioVerifier_->open(body.left(12), body.mid(12, 16), body.mid(28), &pcm)
                        && audioDev_)
                        audioDev_->write(pcm);
                }
            });

            // 剪贴板通道：+2 端口，连不上只影响剪贴板
            if (opt_.clipboard)
                clipboard_->start(opt_.host, quint16(opt_.port + 2), opt_.psk);

            heartbeat_.start();

            // 画面传输决策，三种取值见 SessionOptions::Transport。
            // UdpOnly 要特别小心：它在打洞失败时必须把会话掐掉，否则
            // 用户会以为"选了 UDP"而实际在看 TCP —— 那比报错更误导。
            const bool wantUdp = (opt_.transport != SessionOptions::Transport::TcpOnly);
            if (wantUdp)
            {
                if (reply->udpCoordinate.isEmpty())
                {
                    // 服务端没开 UDP 侧（TETHRLINK_UDP=0）或 STUN 全灭。
                    const QString why = QStringLiteral("服务端未提供 UDP 坐标");
                    if (opt_.transport == SessionOptions::Transport::UdpOnly)
                    {
                        setState(State::Error, QStringLiteral("要求仅 UDP，但%1").arg(why));
                        sock_.abort();
                        return;
                    }
                    emit logLine(QStringLiteral("%1，走 TCP").arg(why));
                }
                else if (!tryUdp(reply->udpCoordinate))
                {
                    if (opt_.transport == SessionOptions::Transport::UdpOnly)
                    {
                        setState(State::Error, QStringLiteral("要求仅 UDP，但打洞失败"));
                        sock_.abort();
                        return;
                    }
                    // PreferUdp：已退回 TCP，tryUdp 内部打过日志了
                }
            }
            else
            {
                emit logLine(QStringLiteral("已按设置强制走 TCP（跳过打洞）"));
            }

            // 注意 handshake_ 此刻已经不含应答头、也不含坐标行 ——
            // parseReply 是就地摘掉的，剩下的正好是可能已经跟进来的首帧。
            if (!handshake_.isEmpty())
            {
                rx_ += handshake_;
                handshake_.clear();
                onReadyRead();  // 应答后面可能已经跟了首帧
            }
            return;
        }

        // UDP 直连生效时，服务端把帧全写进 UDP 了，这条 TCP 流里不再有
        // 帧（只有服务端空闲时可能残留几次写入）。继续解析它只会把
        // 无关字节当帧长度读。输入/音频/剪贴板都另走连接，不受影响。
        // 但这条流仍然有意义：服务端停止时会写一个控制帧。所以要在这里
        // 攒够 5 字节判一次，而不是直接 return —— 直接丢掉的话，UDP 模式下
        // 服务端停了界面只会停在最后一帧，要等 UDP 静默超时才回连接页。
        if (udpOpen_)
        {
            rx_ += chunk;
            if (rx_.size() >= 5)
            {
                const quint32 magic =
                    qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(rx_.constData()));
                if (magic == proto::kPauseFrameMagic)
                {
                    setState(State::Idle, (quint8(rx_.at(4)) == proto::kPauseSubtypeStopped) ?
                                              QStringLiteral("服务端已停止投屏") :
                                              QStringLiteral("服务端已结束会话"));
                    sock_.abort();
                    return;
                }
                // 不是已知信令：这条流本该是空的，留着只会越攒越多，
                // 截到 4 字节继续等下一个前缀。
                if (rx_.size() > 4)
                    rx_.remove(0, int(rx_.size()) - 4);
            }
            return;
        }

        rx_ += chunk;
        while (rx_.size() >= 4)
        {
            const quint32 len =
                qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(rx_.constData()));
            // 控制帧：服务端主动结束会话。它必然落在下面的"长度异常"分支里
            // （0xFFFFFFFF 远超合帧上限），所以必须先于那一步判断，否则用户
            // 点停止时界面报的是"帧长度异常，断开"。
            if (len == proto::kPauseFrameMagic) [[unlikely]]
            {
                if (rx_.size() < 5)
                    break;  // 子类型字节还没到，等下一次
                const quint8 subtype = quint8(rx_.at(4));
                /**
     * 隐私模式状态：`0xFFFFFFFF | 2 | value`，共 6 个字节。
     *
     * 它不是"会话结束" —— 吃掉这 6 个字节接着解析下一帧。原来这里只有
     * "停止"一种子类型，任何 0xFFFFFFFF 都 abort，于是 PC 端一动隐私开关，
     * 桌面客户端就把自己断了。
     */
                if (subtype == proto::kControlSubtypePrivacy)
                {
                    if (rx_.size() < 6)
                        break;  // 值字节还没到
                    const bool on = quint8(rx_.at(5)) != 0;
                    rx_.remove(0, 6);
                    qInfo("tethrlink: 隐私模式 → %s", on ? "开" : "关");
                    continue;
                }
                setState(State::Idle, (subtype == proto::kPauseSubtypeStopped) ?
                                          QStringLiteral("服务端已停止投屏") :
                                          QStringLiteral("服务端已结束会话"));
                sock_.abort();
                return;
            }
            if (len < quint32(crypto::kIvLen + crypto::kTagLen) || len > 32u * 1024u * 1024u)
                [[unlikely]]
            {
                setState(State::Error, QStringLiteral("帧长度异常（%1），断开").arg(len));
                sock_.abort();
                return;
            }
            if (rx_.size() < int(4 + len))
                break;
            QByteArray body = rx_.mid(4, int(len));
            rx_.remove(0, int(4 + len));

            QByteArray plain;
            if (!verifier_->open(body.left(12), body.mid(12, 16), body.mid(28), &plain))
                [[unlikely]]
                continue;  // 单帧失败只丢这一帧，不断连接
            emit frameReady(plain, codec_);
        }
    }

    bool Session::tryUdp(const QByteArray &coordinate)
    {
        const auto coord = p2p::PeerInfo::decode(coordinate);

        // 候选端点按「该先试哪个」排。注意**不能**因为"没有公网坐标"
        // 就整体放弃：USB 共享 / 同一 Wi-Fi / Tailscale 这些场景下服务端
        // 压根不需要公网映射，报上来的内网地址才是正路，而且直连比绕
        // 网关的映射更快。
        QList<p2p::Endpoint> candidates;
        if (coord)
        {
            // 内网优先：同网段时直连不经过 NAT，延迟最低。
            for (const QString &s : coord->localAddrs)
            {
                const QHostAddress a(s);
                if (a.isNull() || !p2p::isSameSubnet(a))
                    continue;  // 试了也是超时，白白拖慢握手
                candidates.append(p2p::Endpoint{a, coord->localPort});
            }
            if (coord->external.valid())
                candidates.append(coord->external);

            if (coord->external.valid())
                emit logLine(QStringLiteral("服务端公网映射：%1（%2）")
                                 .arg(coord->external.toString(),
                                      coord->stable ? QStringLiteral("稳定") :
                                                      QStringLiteral("可能不稳定")));
        }

        // 兜里再留一手：坐标解析失败时，直接用握手连上的那个地址试
        // UDP 同端口。同网段场景下这一条就够 —— 服务端的 UDP 侧与 TCP
        // 绑的是同一个端口号，这是协议里的约定（见 server_core 的
        // probe_udp_socket）。
        if (candidates.isEmpty())
        {
            const QHostAddress direct(opt_.host);
            if (!direct.isNull())
                candidates.append(p2p::Endpoint{direct, opt_.port});
        }

        if (candidates.isEmpty())
        {
            emit logLine(QStringLiteral("没有可用的 UDP 端点，走 TCP"));
            return false;
        }

        for (const auto &hole : candidates)
        {
            if (!udp_->bindLocal())
            {
                emit logLine(QStringLiteral("UDP 本地绑定失败，继续走 TCP"));
                return false;
            }
            udp_->setKeys(keys_);
            udp_->setPeer(hole);

            // 直连场景不说"打洞"：那会让人以为必须穿透 NAT 才能用 UDP，
            // 而实际同网段是最常见、也是最快的情况。
            const bool direct = p2p::isSameSubnet(hole.addr);
            emit logLine(direct ? QStringLiteral("尝试 UDP 直连 → %1 …").arg(hole.toString()) :
                                  QStringLiteral("尝试 UDP 打洞 → %1 …").arg(hole.toString()));
            if (!udp_->punch(hole))
            {
                emit logLine(QStringLiteral("→ %1 没通").arg(hole.toString()));
                continue;
            }

            udp_->start();
            udpOpen_ = true;
            setState(State::Streaming, QStringLiteral("已切换 UDP 直连 %1（%2×%3）")
                                           .arg(hole.toString())
                                           .arg(streamSize_.width())
                                           .arg(streamSize_.height()));
            return true;
        }

        emit logLine(QStringLiteral("UDP 打洞未成功，改用 TCP 传画面"));
        return false;
    }

    void Session::onUdpFrame(const QByteArray &payload)
    {
        // tlstream 发出来的 payload 已经是 iv|tag|ct（AES-256-CTR + HMAC），
        // 与 TCP 路径上 len(4) 之后的 body 完全同构 —— 所以这里用同一个
        // verifier_ 解，解出来的明文直接进解码器。
        if (!verifier_ || payload.size() < crypto::kIvLen + crypto::kTagLen) [[unlikely]]
            return;
        QByteArray plain;
        if (!verifier_->open(payload.left(crypto::kIvLen),
                             payload.mid(crypto::kIvLen, crypto::kTagLen),
                             payload.mid(crypto::kIvLen + crypto::kTagLen), &plain))
            return;  // 单帧失败只丢这一帧
        emit frameReady(plain, codec_);
    }

    void Session::sendInput(uint8_t type, const QByteArray &plain)
    {
        if (!cryptor_ || sock_.state() != QAbstractSocket::ConnectedState)
            return;
        const QByteArray sealed = cryptor_->sealInput(type, plain);
        QByteArray frame;
        frame.append(char(type));
        frame.append(char(sealed.size() & 0xff));
        frame += sealed;
        sock_.write(frame);
    }

    void Session::pointerMove(float nx, float ny)
    {
        QByteArray p(8, '\0');
        qToBigEndian<float>(nx, p.data());
        qToBigEndian<float>(ny, p.data() + 4);
        sendInput(proto::PointerMotion, p);
    }

    void Session::pointerButton(int index, bool pressed)
    {
        QByteArray p(2, '\0');
        p[0] = char(index);
        p[1] = char(pressed ? 1 : 0);
        sendInput(proto::PointerButton, p);
    }

    void Session::pointerAxis(float dx, float dy)
    {
        QByteArray p(8, '\0');
        qToBigEndian<float>(dx, p.data());
        qToBigEndian<float>(dy, p.data() + 4);
        sendInput(proto::PointerAxis, p);
    }

    void Session::keyPress(uint32_t codepoint)
    {
        QByteArray p(8, '\0');
        qToBigEndian<quint32>(codepoint, p.data());
        sendInput(proto::Keyboard, p);
    }

    void Session::keyHid(uint8_t usage, bool pressed)
    {
        QByteArray p(8, '\0');
        p[0] = char(usage);
        p[1] = char(pressed ? 1 : 0);
        p[2] = 0;  // 修饰掩码：客户端把修饰键也当独立 usage 发，这里留 0
        sendInput(proto::KeyHid, p);
    }

    void Session::tapKeys(const QList<uint8_t> &usages)
    {
        if (usages.isEmpty())
            return;
        int delay = 0;
        for (uint8_t u : usages)
        {
            QTimer::singleShot(delay, this, [this, u] { keyHid(u, true); });
            delay += 15;
        }
        for (int i = usages.size() - 1; i >= 0; --i)
        {
            const uint8_t u = usages.at(i);
            QTimer::singleShot(delay, this, [this, u] { keyHid(u, false); });
            delay += 15;
        }
    }

    void Session::setAudioRoute(int mode)
    {
        QByteArray p(1, char(mode));
        sendInput(proto::AudioRoute, p);
    }

    void Session::requestPower(int action)
    {
        QByteArray p(1, char(action));
        sendInput(proto::Power, p);
    }
}  // namespace tl
