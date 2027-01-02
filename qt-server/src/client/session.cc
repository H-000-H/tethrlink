#include "client/session.hh"

#ifdef TETHRLINK_HAVE_MULTIMEDIA
#include <QAudioDevice>
#include <QAudioFormat>
#include <QMediaDevices>
#endif
#include <QHostInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QtEndian>
#include <cmath>

namespace tl
{
    namespace
    {
        constexpr quint16 kFingerprintPort = 8767;
        constexpr int kFingerprintTimeoutMs = 900;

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
            sock_.write(proto::buildExtension({opt_.caps, opt_.fps, opt_.mirror, opt_.bitrateKbps,
                                               opt_.width, opt_.height, opt_.codecPref,
                                               clientNonce_, opt_.connect}));
            sock_.flush();
            emit logLine(QStringLiteral("[客户端] 扩展块已发送（tag=%1）")
                             .arg(QString::fromLatin1(proto::kClientTag)));
        });

        connect(&sock_, &QTcpSocket::connected, this, &Session::onConnected);
        connect(&sock_, &QTcpSocket::readyRead, this, &Session::onReadyRead);
        connect(&sock_, &QTcpSocket::errorOccurred, this, &Session::onSocketError);

        connect(&audioSock_, &QTcpSocket::connected, this, &Session::onAudioConnected);
        connect(&audioSock_, &QTcpSocket::readyRead, this, &Session::onAudioReadyRead);

        fpSock_.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        fpTimer_.setSingleShot(true);
        connect(&fpSock_, &QUdpSocket::readyRead, this, [this] {
            while (fpSock_.hasPendingDatagrams())
            {
                QByteArray buf(int(fpSock_.pendingDatagramSize()), '\0');
                fpSock_.readDatagram(buf.data(), buf.size());
                if (!probingFp_)
                    continue;
                const auto doc = QJsonDocument::fromJson(buf);
                if (!doc.isObject())
                    continue;
                const QString hex = doc.object().value(QStringLiteral("connect")).toString();
                if (hex.size() == proto::kConnectLen * 2)
                {
                    opt_.connect = QByteArray::fromHex(hex.toLatin1());
                    probingFp_ = false;
                    fpTimer_.stop();
                    emit logLine(QStringLiteral("[客户端] 已获取目标机器指纹（UDP 8767）"));
                    beginTcpConnect();
                    return;
                }
            }
        });
        connect(&fpTimer_, &QTimer::timeout, this, [this] {
            if (!probingFp_)
                return;
            probingFp_ = false;
            if (opt_.connect.size() != proto::kConnectLen)
            {
                setState(State::Error,
                         QStringLiteral("取不到 %1 的机器指纹（UDP 8767 无应答）").arg(opt_.host));
                return;
            }
            beginTcpConnect();
        });

        heartbeat_.setInterval(10'000);
        connect(&heartbeat_, &QTimer::timeout, this, [this] {
            if (state_ == State::Streaming)
                sendInput(proto::Identity, identityPayload());
        });

        clipboard_ = std::make_unique<ClipboardSync>(this);
        connect(clipboard_.get(), &ClipboardSync::logLine, this, &Session::logLine);

        udp_ = std::make_unique<UdpTransport>(this);
        connect(udp_.get(), &UdpTransport::logLine, this, &Session::logLine);
        connect(udp_.get(), &UdpTransport::frameReady, this, &Session::onUdpFrame);
        connect(udp_.get(), &UdpTransport::keyframeNeeded, this, &Session::requestKeyframe);
        connect(udp_.get(), &UdpTransport::lost, this, [this] {
            emit logLine(QStringLiteral("[客户端] UDP 链路静默超时，会话中断"));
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
            emit logLine(QStringLiteral("[客户端] ") + detail);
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
            opt_.deviceName = QStringLiteral("TethrLink-Desktop");
        clientNonce_ = randomBytes(proto::kNonceLen);

        setState(State::Connecting, QStringLiteral("连接 %1:%2 …").arg(opt_.host).arg(opt_.port));
        if (opt_.connect.size() != proto::kConnectLen)
            probeFingerprintAndConnect();
        else
            beginTcpConnect();
    }

    void Session::probeFingerprintAndConnect()
    {
        QHostAddress addr(opt_.host);
        if (addr.isNull())
        {
            const QHostInfo info = QHostInfo::fromName(opt_.host);
            for (const QHostAddress &a : info.addresses())
            {
                if (a.protocol() == QAbstractSocket::IPv4Protocol)
                {
                    addr = a;
                    break;
                }
            }
        }
        if (addr.isNull())
        {
            setState(State::Error, QStringLiteral("无法解析目标地址：%1").arg(opt_.host));
            return;
        }
        if (fpSock_.state() == QAbstractSocket::UnconnectedState)
            (void)fpSock_.bind(QHostAddress::AnyIPv4, 0);
        probingFp_ = true;
        fpSock_.writeDatagram(QByteArrayLiteral("TLDISC"), addr, kFingerprintPort);
        fpTimer_.start(kFingerprintTimeoutMs);
    }

    void Session::beginTcpConnect()
    {
        sock_.setSocketOption(QAbstractSocket::LowDelayOption, 1);
        sock_.connectToHost(opt_.host, opt_.port);
    }

    void Session::stop()
    {
        probingFp_ = false;
        fpTimer_.stop();
        heartbeat_.stop();
        extTimer_.stop();
        if (sock_.state() != QAbstractSocket::UnconnectedState)
            sock_.abort();
        if (audioSock_.state() != QAbstractSocket::UnconnectedState)
            audioSock_.abort();
        if (clipboard_)
            clipboard_->stop();
        if (udp_)
            udp_->stop();
#ifdef TETHRLINK_HAVE_MULTIMEDIA
        if (audioSink_)
        {
            audioSink_->stop();
            audioSink_.reset();
            audioDev_ = nullptr;
        }
#endif
        cryptor_.reset();
        verifier_.reset();
        audioVerifier_.reset();
        audioRx_.clear();
        udpOpen_ = false;
        if (state_ != State::Idle)
            setState(State::Idle, QStringLiteral("已断开"));
    }

    void Session::onConnected()
    {
        sock_.setSocketOption(QAbstractSocket::LowDelayOption, 1);
        QByteArray devId(16, '\0');
        for (int i = 0; i < 16; ++i)
            devId[i] = char(QRandomGenerator::global()->bounded(256));

        // 固定 94 字节 TLHELO + TLX1 扩展块一次写出（对齐 Android HelloMessage.kt，零 120ms 等待）。
        QByteArray hello =
            proto::buildHello({devId, opt_.screen.width(), opt_.screen.height(), opt_.deviceName});
        hello += proto::buildExtension({opt_.caps, opt_.fps, opt_.mirror, opt_.bitrateKbps,
                                        opt_.width, opt_.height, opt_.codecPref, clientNonce_,
                                        opt_.connect});
        sock_.write(hello);
        sock_.flush();
        setState(State::Handshaking, QStringLiteral("握手：已发送 TLHELO+TLX1 (%1×%2)")
                                         .arg(opt_.screen.width())
                                         .arg(opt_.screen.height()));
    }

    void Session::onSocketError()
    {
        if (state_ == State::Idle || state_ == State::Error)
            return;
        setState(State::Error, QStringLiteral("连接错误：%1").arg(sock_.errorString()));
    }

    void Session::onAudioConnected()
    {
        // 5 字节魔数 TLAU1 + 16 字节客户端随机数（与服务端 audio_server.cc 对齐）
        audioSock_.write(QByteArrayLiteral("TLAU1") + audioNonce_);
        audioSock_.flush();
    }

    void Session::onAudioReadyRead()
    {
        audioRx_ += audioSock_.readAll();
        if (!audioVerifier_)
        {
            if (audioRx_.size() < 16)
                return;
            const QByteArray nonce = audioRx_.left(16);
            audioRx_.remove(0, 16);
            const auto keys = crypto::derive(opt_.psk, audioNonce_, nonce);
            audioVerifier_ = std::make_unique<crypto::Verifier>(keys);

#ifdef TETHRLINK_HAVE_MULTIMEDIA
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
#endif
        }
        while (audioRx_.size() >= 4)
        {
            const quint32 len =
                qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(audioRx_.constData()));
            if (audioRx_.size() < int(4 + len))
                break;
            const QByteArray body = audioRx_.mid(4, int(len));
            audioRx_.remove(0, int(4 + len));
            if (body.size() < crypto::kIvLen + crypto::kTagLen)
                continue;
            QByteArray pcm;
            if (audioVerifier_->open(body.left(12), body.mid(12, 16), body.mid(28), &pcm))
            {
#ifdef TETHRLINK_HAVE_MULTIMEDIA
                if (audioDev_)
                    audioDev_->write(pcm);
#endif
            }
        }
    }

    void Session::onReadyRead()
    {
        const QByteArray chunk = sock_.readAll();
        if (chunk.isEmpty())
            return;

        if (state_ != State::Streaming)
        {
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

            if (reply->serverConnect != opt_.connect)
            {
                setState(State::Error,
                         QStringLiteral("connect 校验失败：应答方与目标机器指纹不符"));
                sock_.abort();
                return;
            }

            streamSize_ = QSize(reply->width, reply->height);
            codec_ = reply->codec;
            inputAllowed_ = reply->inputNegotiated;
            emit inputAllowedChanged(inputAllowed_);

            const auto keys = crypto::derive(opt_.psk, clientNonce_, reply->serverNonce);
            keys_ = keys;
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

#ifdef TETHRLINK_HAVE_MULTIMEDIA
            const quint16 audioPort = quint16(opt_.port + 3);
            audioNonce_ = randomBytes(16);
            audioRx_.clear();
            audioVerifier_.reset();
            audioSock_.abort();
            audioSock_.connectToHost(opt_.host, audioPort);
#endif

            if (opt_.clipboard)
                clipboard_->start(opt_.host, quint16(opt_.port + 2), opt_.psk);

            heartbeat_.start();

            const bool wantUdp = (opt_.transport != SessionOptions::Transport::TcpOnly);
            if (wantUdp)
            {
                if (reply->udpCoordinate.isEmpty())
                {
                    const QString why = QStringLiteral("服务端未提供 UDP 坐标");
                    if (opt_.transport == SessionOptions::Transport::UdpOnly)
                    {
                        setState(State::Error, QStringLiteral("要求仅 UDP，但%1").arg(why));
                        sock_.abort();
                        return;
                    }
                    emit logLine(QStringLiteral("[客户端] %1，走 TCP").arg(why));
                }
                else if (!tryUdp(reply->udpCoordinate))
                {
                    if (opt_.transport == SessionOptions::Transport::UdpOnly)
                    {
                        setState(State::Error, QStringLiteral("要求仅 UDP，但打洞失败"));
                        sock_.abort();
                        return;
                    }
                }
            }
            else
            {
                emit logLine(QStringLiteral("[客户端] 已按设置强制走 TCP"));
            }

            if (!handshake_.isEmpty())
            {
                rx_ += handshake_;
                handshake_.clear();
                onReadyRead();
            }
            return;
        }

        if (udpOpen_)
        {
            rx_ += chunk;
            while (rx_.size() >= 5)
            {
                const quint32 magic =
                    qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(rx_.constData()));
                if (magic == proto::kPauseFrameMagic)
                {
                    const quint8 subtype = quint8(rx_.at(4));
                    if (subtype == proto::kControlSubtypePrivacy)
                    {
                        if (rx_.size() < 6)
                            return;
                        const bool on = quint8(rx_.at(5)) != 0;
                        rx_.remove(0, 6);
                        emit privacyChanged(on);
                        continue;
                    }
                    if (subtype == proto::kControlSubtypeNotice
                        || subtype == proto::kControlSubtypeSwitchUdp)
                    {
                        if (rx_.size() < 6)
                            return;
                        rx_.remove(0, 6);
                        continue;
                    }
                    if (subtype == proto::kControlSubtypeInput)
                    {
                        if (rx_.size() < 6)
                            return;
                        const bool allowed = quint8(rx_.at(5)) != 0;
                        rx_.remove(0, 6);
                        inputAllowed_ = allowed;
                        emit inputAllowedChanged(allowed);
                        emit logLine(allowed ? QStringLiteral("[客户端] 服务端已允许远程输入控制") :
                                               QStringLiteral("[客户端] 服务端已禁止远程输入控制（仅观看）"));
                        continue;
                    }
                    if (subtype == proto::kControlSubtypeFallback)
                    {
                        if (rx_.size() < 6)
                            return;
                        rx_.remove(0, 6);
                        if (udp_)
                            udp_->setStandby(true);
                        udpOpen_ = false;
                        emit logLine(QStringLiteral(
                            "[客户端] 服务端通知 UDP 退化，无损切回 TCP（待机等待 P2P 冷却恢复）"));
                        break;
                    }
                    setState(State::Idle, (subtype == proto::kPauseSubtypeStopped) ?
                                              QStringLiteral("服务端已停止投屏") :
                                              QStringLiteral("服务端已结束会话"));
                    sock_.abort();
                    return;
                }
                if (rx_.size() > 4)
                    rx_.remove(0, int(rx_.size()) - 4);
                else
                    return;
            }
            if (udpOpen_)
                return;
        }
        else
        {
            rx_ += chunk;
        }

        while (rx_.size() >= 4)
        {
            const quint32 len =
                qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(rx_.constData()));
            if (len == proto::kPauseFrameMagic)
            {
                if (rx_.size() < 5)
                    break;
                const quint8 subtype = quint8(rx_.at(4));
                if (subtype == proto::kControlSubtypePrivacy)
                {
                    if (rx_.size() < 6)
                        break;
                    const bool on = quint8(rx_.at(5)) != 0;
                    rx_.remove(0, 6);
                    emit privacyChanged(on);
                    continue;
                }
                if (subtype == proto::kControlSubtypeNotice
                    || subtype == proto::kControlSubtypeFallback)
                {
                    if (rx_.size() < 6)
                        break;
                    rx_.remove(0, 6);
                    continue;
                }
                if (subtype == proto::kControlSubtypeSwitchUdp)
                {
                    if (rx_.size() < 6)
                        break;
                    rx_.remove(0, 6);
                    if (udp_)
                    {
                        udp_->setStandby(false);
                        udpOpen_ = true;
                        emit logLine(QStringLiteral("[客户端] UDP P2P 探测恢复，已无损切回 UDP 直连"));
                        break;
                    }
                    continue;
                }
                if (subtype == proto::kControlSubtypeInput)
                {
                    if (rx_.size() < 6)
                        break;
                    const bool allowed = quint8(rx_.at(5)) != 0;
                    rx_.remove(0, 6);
                    inputAllowed_ = allowed;
                    emit inputAllowedChanged(allowed);
                    emit logLine(allowed ? QStringLiteral("[客户端] 服务端已允许远程输入控制") :
                                           QStringLiteral("[客户端] 服务端已禁止远程输入控制（仅观看）"));
                    continue;
                }
                setState(State::Idle, (subtype == proto::kPauseSubtypeStopped) ?
                                          QStringLiteral("服务端已停止投屏") :
                                          QStringLiteral("服务端已结束会话"));
                sock_.abort();
                return;
            }
            if (len < quint32(crypto::kIvLen + crypto::kTagLen) || len > 32u * 1024u * 1024u)
            {
                setState(State::Error, QStringLiteral("帧长度异常（%1），断开").arg(len));
                sock_.abort();
                return;
            }
            if (rx_.size() < int(4 + len))
                break;
            const QByteArray body = rx_.mid(4, int(len));
            rx_.remove(0, int(4 + len));

            QByteArray plain;
            if (!verifier_->open(body.left(12), body.mid(12, 16), body.mid(28), &plain))
                continue;
            emit frameReady(plain, codec_);
        }
    }

    bool Session::tryUdp(const QByteArray &coordinate)
    {
        const auto coord = p2p::PeerInfo::decode(coordinate);
        QList<p2p::Endpoint> candidates;
        if (coord)
        {
            for (const QString &s : coord->localAddrs)
            {
                const QHostAddress a(s);
                if (a.isNull() || !p2p::isSameSubnet(a))
                    continue;
                candidates.append(p2p::Endpoint{a, coord->localPort});
            }
            if (coord->external.valid())
                candidates.append(coord->external);
        }
        const QHostAddress direct(opt_.host);
        if (!direct.isNull())
        {
            const p2p::Endpoint ep{direct, opt_.port};
            bool exists = false;
            for (const auto &c : candidates)
            {
                if (c.addr == ep.addr && c.port == ep.port)
                {
                    exists = true;
                    break;
                }
            }
            if (!exists)
                candidates.append(ep);
        }

        if (candidates.isEmpty())
        {
            emit logLine(QStringLiteral("[客户端] 没有可用的 UDP 端点，走 TCP"));
            return false;
        }

        for (const auto &hole : candidates)
        {
            if (!udp_->bindLocal())
            {
                emit logLine(QStringLiteral("[客户端] UDP 本地绑定失败，继续走 TCP"));
                return false;
            }
            udp_->setKeys(keys_);
            udp_->setPeer(hole);

            const bool directNet = p2p::isSameSubnet(hole.addr);
            emit logLine(directNet ?
                             QStringLiteral("[客户端] 尝试 UDP 直连 → %1 …").arg(hole.toString()) :
                             QStringLiteral("[客户端] 尝试 UDP 打洞 → %1 …").arg(hole.toString()));
            if (!udp_->punch(hole))
            {
                emit logLine(QStringLiteral("[客户端] → %1 未通").arg(hole.toString()));
                continue;
            }

            udp_->start();
            udpOpen_ = true;
            setState(State::Streaming, QStringLiteral("UDP 直连 %1（%2×%3）")
                                           .arg(hole.toString())
                                           .arg(streamSize_.width())
                                           .arg(streamSize_.height()));
            return true;
        }

        emit logLine(QStringLiteral("[客户端] UDP 打洞未成功，改用 TCP 传画面"));
        return false;
    }

    void Session::onUdpFrame(const QByteArray &payload)
    {
        if (!verifier_ || payload.size() < crypto::kIvLen + crypto::kTagLen)
            return;
        QByteArray plain;
        if (!verifier_->open(payload.left(crypto::kIvLen),
                             payload.mid(crypto::kIvLen, crypto::kTagLen),
                             payload.mid(crypto::kIvLen + crypto::kTagLen), &plain))
            return;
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
        if (!inputAllowed_)
            return;
        QByteArray p(8, '\0');
        qToBigEndian<float>(nx, p.data());
        qToBigEndian<float>(ny, p.data() + 4);
        sendInput(proto::PointerMotion, p);
    }

    void Session::pointerButton(int index, bool pressed)
    {
        if (!inputAllowed_)
            return;
        QByteArray p(2, '\0');
        p[0] = char(index);
        p[1] = char(pressed ? 1 : 0);
        sendInput(proto::PointerButton, p);
    }

    void Session::pointerAxis(float dx, float dy)
    {
        if (!inputAllowed_)
            return;
        QByteArray p(8, '\0');
        qToBigEndian<float>(dx, p.data());
        qToBigEndian<float>(dy, p.data() + 4);
        sendInput(proto::PointerAxis, p);
    }

    void Session::keyPress(uint32_t codepoint)
    {
        if (!inputAllowed_)
            return;
        QByteArray p(8, '\0');
        qToBigEndian<quint32>(codepoint, p.data());
        sendInput(proto::Keyboard, p);
    }

    void Session::keyHid(uint8_t usage, bool pressed)
    {
        if (!inputAllowed_)
            return;
        QByteArray p(8, '\0');
        p[0] = char(usage);
        p[1] = char(pressed ? 1 : 0);
        p[2] = 0;
        sendInput(proto::KeyHid, p);
    }

    void Session::tapKeys(const QList<uint8_t> &usages)
    {
        if (!inputAllowed_ || usages.isEmpty())
            return;
        // TCP 控制流严格保序，按顺序写入按下与抬起帧即可，无需定时器延迟。
        for (uint8_t u : usages)
            keyHid(u, true);
        for (int i = usages.size() - 1; i >= 0; --i)
            keyHid(usages.at(i), false);
    }

    void Session::setAudioRoute(int mode)
    {
        sendInput(proto::AudioRoute, QByteArray(1, char(mode)));
    }

    void Session::setPrivacy(bool on)
    {
        if (!inputAllowed_)
            return;
        sendInput(proto::Privacy, QByteArray(1, char(on ? 1 : 0)));
    }

    void Session::requestKeyframe()
    {
        sendInput(proto::RequestKeyframe, QByteArray(1, char(1)));
    }

    void Session::requestPower(int action)
    {
        if (!inputAllowed_)
            return;
        sendInput(proto::Power, QByteArray(1, char(action)));
    }
}  // namespace tl
