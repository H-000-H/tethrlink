#include "platform/linux/click_feedback.hh"

#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <gio/gio.h>
#include <xcb/shape.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#include <cairo/cairo.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <print>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "core/safe_print.hh"

namespace tethrlink::rd
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        // 轻量落点提示：满扩直径默认 72px（约原 ClickShow 150 的一半），只标明落点、不抢画面。
        constexpr double kDefaultIndicatorSize = 72.0;
        // 淡波纹从 0.35 倍扩到 1.0 倍，0.28s 内淡出完毕。
        constexpr double kDownAnimSec = 0.28;
        constexpr double kRingStrokeWidth = 1.75;
        // Keyviz `MIN_CLICK_DISPLAY_MS = 200`：30~60fps 投屏下短于一帧窗口的触点会被编码器直接跳过。
        constexpr double kMinTouchHoldSec = 0.2;
        // 触点抬起淡出时长。
        constexpr double kHaloReleaseSec = 0.16;
        // 触点柔点半径占满扩直径的比例：0.16 * 72 ≈ 11.5px。
        constexpr double kHaloRadiusRatio = 0.16;

        // 池容量：10 指触点光晕 + 10 个按下波纹 + 鼠标连击余量。
        constexpr int kPoolSize = 32;
        constexpr std::int64_t kFrameStepNs = 16 * 1000 * 1000;  // 动画帧间隔约 60fps

        struct Rgba
        {
            double r;
            double g;
            double b;
        };

        // 默认回退色：GNOME 系统默认强调蓝（libadwaita AdwAccentColor BLUE = #3584e4）。
        constexpr Rgba kFallbackAccent{0x35 / 255.0, 0x84 / 255.0, 0xE4 / 255.0};

        [[nodiscard]] auto hex_color(const char *hex, Rgba fallback) noexcept -> Rgba
        {
            if (hex == nullptr || *hex == '\0')
                return fallback;
            if (*hex == '#')
                ++hex;
            if (std::strlen(hex) != 6)
                return fallback;
            char *end = nullptr;
            const unsigned long v = std::strtoul(hex, &end, 16);
            if (end != hex + 6)
                return fallback;
            return Rgba{static_cast<double>((v >> 16) & 0xFF) / 255.0,
                        static_cast<double>((v >> 8) & 0xFF) / 255.0,
                        static_cast<double>(v & 0xFF) / 255.0};
        }

        // libadwaita `adw_accent_color_to_rgba` 官方色表（GNOME 设置里 9 个强调色圆点原值）。
        [[nodiscard]] auto gnome_accent_by_nick(const std::string &nick) noexcept -> Rgba
        {
            if (nick == "blue")
                return hex_color("#3584e4", kFallbackAccent);
            if (nick == "teal")
                return hex_color("#2190a4", kFallbackAccent);
            if (nick == "green")
                return hex_color("#3a944a", kFallbackAccent);
            if (nick == "yellow")
                return hex_color("#c88800", kFallbackAccent);
            if (nick == "orange")
                return hex_color("#ed5b00", kFallbackAccent);
            if (nick == "red")
                return hex_color("#e62d42", kFallbackAccent);
            if (nick == "pink")
                return hex_color("#d56199", kFallbackAccent);
            if (nick == "purple")
                return hex_color("#9141ac", kFallbackAccent);
            if (nick == "slate")
                return hex_color("#6f8396", kFallbackAccent);
            return kFallbackAccent;
        }

        /**
         * 读取当前系统强调色（跟随系统外观设置即时生效）：
         *  - `TETHRLINK_CLICK_FX_COLOR=#RRGGBB` 可手动指定覆盖；
         *  - 默认读 GNOME GSettings `org.gnome.desktop.interface accent-color`；
         *  - 非 GNOME 环境（无此 schema）回退默认蓝。
         * 只在渲染线程处理 Down/Click 命令时调用，dconf 走本地共享内存缓存，无磁盘 IO。
         */
        // 渲染线程私有 GLib MainContext：专门派发 dconf 变更信号到本特效的 GSettings 缓存，
        // 不碰进程全局默认 MainContext（避免抢走会话 / GStreamer 的消息分发）。
        thread_local GMainContext *t_fx_ctx = nullptr;

        struct FxContextGuard
        {
            FxContextGuard()
            {
                t_fx_ctx = g_main_context_new();
                g_main_context_push_thread_default(t_fx_ctx);
            }
            ~FxContextGuard()
            {
                if (t_fx_ctx != nullptr)
                {
                    g_main_context_pop_thread_default(t_fx_ctx);
                    g_main_context_unref(t_fx_ctx);
                    t_fx_ctx = nullptr;
                }
            }
        };

        [[nodiscard]] auto system_accent_color() noexcept -> Rgba
        {
            static GSettings *settings = []() -> GSettings * {
                GSettingsSchemaSource *src = g_settings_schema_source_get_default();
                if (src == nullptr)
                    return nullptr;
                GSettingsSchema *schema =
                    g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE);
                if (schema == nullptr)
                    return nullptr;
                GSettings *s = g_settings_new_full(schema, nullptr, nullptr);
                g_settings_schema_unref(schema);
                return s;
            }();

            static const char *override_hex = ::getenv("TETHRLINK_CLICK_FX_COLOR");
            if (override_hex != nullptr && *override_hex != '\0')
                return hex_color(override_hex, kFallbackAccent);

            if (settings == nullptr)
                return kFallbackAccent;

            // GSettings 收到 dconf 变更信号后才刷新内部缓存；本线程不跑 GLib 主循环，
            // 所以读值前在自己的私有 context 上把已到达的变更事件非阻塞派发完。
            if (t_fx_ctx != nullptr)
            {
                while (g_main_context_iteration(t_fx_ctx, FALSE))
                {
                }
            }
            GVariant *v = g_settings_get_value(settings, "accent-color");
            if (v == nullptr)
                return kFallbackAccent;
            Rgba out = kFallbackAccent;
            if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING))
                out = gnome_accent_by_nick(g_variant_get_string(v, nullptr));
            g_variant_unref(v);
            return out;
        }

        enum class CmdKind
        {
            TouchDown,
            TouchMove,
            TouchUp,
            TouchCancelSlot,
            ClearTouches,
            MouseClick,
        };

        struct Command
        {
            CmdKind kind = CmdKind::TouchMove;
            std::uint8_t slot = 0;
            std::uint16_t evdev = 0;
            double gx = 0.0;
            double gy = 0.0;
        };

        enum class EffectKind
        {
            RippleDown,
            TouchHalo,
        };

        struct PoolWindow;

        struct Effect
        {
            EffectKind kind = EffectKind::RippleDown;
            std::uint8_t slot = 0;
            Rgba color = kFallbackAccent;
            double gx = 0.0;
            double gy = 0.0;
            Clock::time_point started_at{};

            // Halo 抬起状态：未到 release_at 前保持满亮度驻留（满足最短显示 200ms）。
            bool releasing = false;
            Clock::time_point release_at{};

            // 仅渲染线程读写的池绑定状态。
            PoolWindow *pool = nullptr;
            double drawn_gx = 0.0;
            double drawn_gy = 0.0;
            bool dirty = true;
        };

        struct PoolWindow
        {
            xcb_window_t win = 0;
            xcb_gc_t gc = static_cast<xcb_gc_t>(0);
            cairo_surface_t *surf = nullptr;
            cairo_t *cr = nullptr;
            Effect *owner = nullptr;
            bool mapped = false;
        };

        [[nodiscard]] auto indicator_size() noexcept -> double
        {
            static const double size = [] {
                const char *env = ::getenv("TETHRLINK_CLICK_FX_SIZE");
                if (env == nullptr || *env == '\0')
                    return kDefaultIndicatorSize;
                char *end = nullptr;
                const double v = std::strtod(env, &end);
                if (end == env || !std::isfinite(v))
                    return kDefaultIndicatorSize;
                return std::clamp(v, 32.0, 200.0);
            }();
            return size;
        }

        [[nodiscard]] auto seconds_between(Clock::time_point from, Clock::time_point to) noexcept
            -> double
        {
            return std::chrono::duration<double>(to - from).count();
        }

        [[nodiscard]] auto clamp01(double t) noexcept -> double
        {
            return std::clamp(t, 0.0, 1.0);
        }

        void drain_fd(int fd) noexcept
        {
            std::uint64_t buf = 0;
            while (::read(fd, &buf, sizeof(buf)) > 0)
            {
            }
        }

    }  // namespace

    struct ClickFeedback::Impl
    {
        std::mutex cmd_mu_;
        std::vector<Command> pending_cmds_;
        std::atomic<bool> stop_{false};
        std::atomic<bool> broken_{false};
        std::thread thread_;
        int wake_fd_ = -1;
        int timer_fd_ = -1;
        double size_ = indicator_size();
        int win_px_ = static_cast<int>(std::ceil(size_ * 1.2)) + 2;

        Impl()
        {
            win_px_ += (win_px_ % 2);
            wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            timer_fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
            if (wake_fd_ < 0 || timer_fd_ < 0)
            {
                tethrlink::println_stderr(
                             "WARN  ClickFeedback 创建 eventfd/timerfd 失败，点击特效不可用");
                broken_ = true;
                if (wake_fd_ >= 0)
                    ::close(wake_fd_);
                if (timer_fd_ >= 0)
                    ::close(timer_fd_);
                wake_fd_ = -1;
                timer_fd_ = -1;
                return;
            }
            thread_ = std::thread(&Impl::run, this);
        }

        ~Impl()
        {
            stop();
            if (wake_fd_ >= 0)
                ::close(wake_fd_);
            if (timer_fd_ >= 0)
                ::close(timer_fd_);
        }

        void stop() noexcept
        {
            stop_.store(true, std::memory_order_release);
            notify_thread();
            if (thread_.joinable())
                thread_.join();
        }

        void notify_thread() noexcept
        {
            if (wake_fd_ < 0)
                return;
            const std::uint64_t one = 1;
            (void)::write(wake_fd_, &one, sizeof(one));
        }

        void push(Command cmd) noexcept
        {
            if (broken_.load(std::memory_order_relaxed) || stop_.load(std::memory_order_relaxed))
                return;
            {
                std::lock_guard<std::mutex> lk(cmd_mu_);
                // 队列积压兜底（例如特效已故障但还没置 broken_）：限制长度避免无界增长。
                if (pending_cmds_.size() >= 512)
                    return;
                pending_cmds_.push_back(cmd);
            }
            notify_thread();
        }

        void run() noexcept;
    };

    namespace
    {
        /**
 * 把 Cairo 效果画到池窗口的内存表面（预乘 ARGB32）并整体推给 X 窗口。
 *
 * `xcb_put_image` 覆盖窗口全部像素，因此清屏后的透明区域会同步清掉上一帧像素，
 * 不会留下拖影（在 GNOME PipeWire 帧里实测验证过：波纹消失后无残影）。
 */
        void render_effect_to_window(cairo_t *cr, cairo_surface_t *surf, int win_px, double size,
                                     const Effect &e, Clock::time_point now) noexcept
        {
            const double c = static_cast<double>(win_px) / 2.0;

            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
            cairo_paint(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

            if (e.kind == EffectKind::RippleDown)
            {
                const double t_sec = seconds_between(e.started_at, now);
                const double t = clamp01(t_sec / kDownAnimSec);
                const double radius = size * (0.35 + 0.65 * t) / 2.0;
                // 细圈低透明度淡出：只在余光里轻轻一闪，不形成醒目圆环。
                const double alpha = 0.42 * (1.0 - t) * (1.0 - t);

                cairo_set_source_rgba(cr, e.color.r, e.color.g, e.color.b, alpha);
                cairo_set_line_width(cr, kRingStrokeWidth);
                cairo_arc(cr, c, c, radius, 0.0, 6.283185307179586);
                cairo_stroke(cr);

                // 落点小柔点：前 0.22s 内收缩淡出，第一眼能定位“点在哪”，随后立刻消失。
                if (t_sec < 0.22)
                {
                    const double ct = clamp01(t_sec / 0.22);
                    const double dot_r = size * 0.11 * (1.0 - 0.35 * ct);
                    cairo_set_source_rgba(cr, e.color.r, e.color.g, e.color.b, 0.38 * (1.0 - ct));
                    cairo_arc(cr, c, c, dot_r, 0.0, 6.283185307179586);
                    cairo_fill(cr);
                }
            }
            else
            {
                double mult = 1.0;
                double shrink = 1.0;
                if (e.releasing && now >= e.release_at)
                {
                    const double t = clamp01(seconds_between(e.release_at, now) / kHaloReleaseSec);
                    mult = 1.0 - t;
                    shrink = 1.0 - 0.35 * t;
                }
                const double hr = size * kHaloRadiusRatio * shrink;

                // 按住时的触点提示：无白描边的柔和半透明小圆点，不遮挡下方按钮文字。
                cairo_set_source_rgba(cr, e.color.r, e.color.g, e.color.b, 0.24 * mult);
                cairo_arc(cr, c, c, hr, 0.0, 6.283185307179586);
                cairo_fill(cr);
            }

            cairo_surface_flush(surf);
        }

        void push_surface_to_x(xcb_connection_t *conn, const PoolWindow &pw) noexcept
        {
            unsigned char *data = cairo_image_surface_get_data(pw.surf);
            if (data == nullptr)
                return;
            const uint32_t data_len = static_cast<uint32_t>(
                cairo_image_surface_get_stride(pw.surf) * cairo_image_surface_get_height(pw.surf));
            xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pw.win, pw.gc,
                          static_cast<uint16_t>(cairo_image_surface_get_width(pw.surf)),
                          static_cast<uint16_t>(cairo_image_surface_get_height(pw.surf)), 0, 0, 0,
                          32, data_len, data);
        }

        [[nodiscard]] auto find_halo(std::vector<std::unique_ptr<Effect>> &effects,
                                     std::uint8_t slot) noexcept -> Effect *
        {
            for (auto &p : effects)
                if (p->kind == EffectKind::TouchHalo && p->slot == slot && !p->releasing)
                    return p.get();
            return nullptr;
        }

        void detach_pool_window(xcb_connection_t *conn, PoolWindow &pw) noexcept
        {
            if (pw.mapped && pw.win != 0)
                xcb_unmap_window(conn, pw.win);
            pw.mapped = false;
            if (pw.owner != nullptr)
            {
                pw.owner->pool = nullptr;
                pw.owner = nullptr;
            }
        }

        void erase_effect(xcb_connection_t *conn, std::vector<std::unique_ptr<Effect>> &effects,
                          std::size_t idx) noexcept
        {
            Effect &e = *effects[idx];
            if (e.pool != nullptr)
                detach_pool_window(conn, *e.pool);
            effects.erase(effects.begin() + static_cast<std::ptrdiff_t>(idx));
        }

        /**
 * 计算桌面逻辑坐标 → XWayland 根窗口坐标。
 * GNOME 默认 `layout-mode = logical`（本机实测为 1），此时 XWayland 根窗口坐标与
 * 全局逻辑坐标 1:1 对应；同时用 X 根尺寸夹紧坐标范围，避免越界坐标产生异常窗口位置。
 */
        [[nodiscard]] auto to_x_root(double logical, double root_extent) noexcept -> int32_t
        {
            const double v = std::clamp(std::round(logical), -32768.0, root_extent - 1.0);
            return static_cast<int32_t>(v);
        }

    }  // namespace

    void ClickFeedback::Impl::run() noexcept
    {
        FxContextGuard fx_ctx_guard;
        (void)system_accent_color();  // 在本线程上下文上完成 GSettings 首次初始化

        int scr_num = 0;
        xcb_connection_t *conn = xcb_connect(nullptr, &scr_num);
        if (xcb_connection_has_error(conn))
        {
            tethrlink::println_stderr( "WARN  ClickFeedback 无法连接 XWayland（DISPLAY），点击特效关闭");
            xcb_disconnect(conn);
            broken_.store(true, std::memory_order_relaxed);
            return;
        }

        xcb_screen_t *root_scr = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
        xcb_window_t root = root_scr->root;
        // XWayland 根尺寸在进程生命周期内会变：镜像会话根只有主屏宽，建立扩展虚拟屏
        // （逻辑坐标在主屏右侧）时根会扩到主屏+虚拟屏总宽。必须按当前根尺寸夹紧，否则
        // 扩展屏上所有点击反馈都会被夹到主屏右边缘（平板画面里完全看不到）。
        double root_w = static_cast<double>(root_scr->width_in_pixels);
        double root_h = static_cast<double>(root_scr->height_in_pixels);
        auto refresh_root_size = [&]() noexcept {
            auto *g = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, root), nullptr);
            if (g != nullptr)
            {
                if (g->width > 0 && g->height > 0)
                {
                    root_w = static_cast<double>(g->width);
                    root_h = static_cast<double>(g->height);
                }
                free(g);
            }
        };

        const xcb_query_extension_reply_t *xfixes = xcb_get_extension_data(conn, &xcb_xfixes_id);
        if (xfixes == nullptr || !xfixes->present)
        {
            tethrlink::println_stderr( "WARN  ClickFeedback 缺少 XFIXES 扩展，无法做鼠标穿透，已关闭");
            xcb_disconnect(conn);
            broken_.store(true, std::memory_order_relaxed);
            return;
        }
        xcb_xfixes_query_version_reply_t *ver_reply =
            xcb_xfixes_query_version_reply(conn, xcb_xfixes_query_version(conn, 3, 0), nullptr);
        if (ver_reply == nullptr)
        {
            tethrlink::println_stderr( "WARN  ClickFeedback XFIXES 版本协商失败，点击特效关闭");
            xcb_disconnect(conn);
            broken_.store(true, std::memory_order_relaxed);
            return;
        }
        free(ver_reply);

        xcb_visualid_t vis_id = 0;
        for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(root_scr); d.rem;
             xcb_depth_next(&d))
        {
            if (d.data->depth != 32)
                continue;
            for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem;
                 xcb_visualtype_next(&v))
            {
                if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR)
                {
                    vis_id = v.data->visual_id;
                    break;
                }
            }
            if (vis_id != 0)
                break;
        }

        if (vis_id == 0)
        {
            tethrlink::println_stderr( "WARN  ClickFeedback 未找到 32-bit ARGB visual，点击特效关闭");
            xcb_disconnect(conn);
            broken_.store(true, std::memory_order_relaxed);
            return;
        }

        xcb_colormap_t cmap = xcb_generate_id(conn);
        xcb_create_colormap(conn, XCB_COLORMAP_ALLOC_NONE, cmap, root, vis_id);

        // 预解析一次 atom，避免每次绘制时往返服务器。
        auto intern_atom = [conn](const char *name, uint16_t len) noexcept -> xcb_atom_t {
            xcb_intern_atom_reply_t *rep =
                xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0, len, name), nullptr);
            if (rep == nullptr)
                return XCB_ATOM_NONE;
            const xcb_atom_t a = rep->atom;
            free(rep);
            return a;
        };
        constexpr char kWmClass[] = "tethrlink-click-fx\0TethrLink";
        constexpr char kNetWmWindowType[] = "_NET_WM_WINDOW_TYPE";
        constexpr char kNetWmWindowTypeNotification[] = "_NET_WM_WINDOW_TYPE_NOTIFICATION";
        const xcb_atom_t atom_wm_class =
            intern_atom("WM_CLASS", static_cast<uint16_t>(sizeof("WM_CLASS") - 1));
        const xcb_atom_t atom_type = intern_atom(kNetWmWindowType, sizeof(kNetWmWindowType) - 1);
        const xcb_atom_t atom_notif_type =
            intern_atom(kNetWmWindowTypeNotification, sizeof(kNetWmWindowTypeNotification) - 1);

        std::vector<PoolWindow> pool(kPoolSize);
        bool pool_ok = true;
        for (int i = 0; i < kPoolSize; ++i)
        {
            PoolWindow &pw = pool[static_cast<std::size_t>(i)];
            pw.win = xcb_generate_id(conn);
            // CW 标志必须按位序号升序排列：BACK_PIXMAP(1), BACK_PIXEL(2), BORDER_PIXEL(4),
            // OVERRIDE_REDIRECT(9), EVENT_MASK(11), COLORMAP(13)。
            // 踩过坑：把 COLORMAP 值放数组首位会被当成 BACK_PIXMAP 解释，直接报 BadPixmap。
            const uint32_t cw_vals[] = {0, 0, 0, 1, XCB_EVENT_MASK_EXPOSURE, cmap};
            const xcb_void_cookie_t ck = xcb_create_window_checked(
                conn, 32, pw.win, root, 0, 0, static_cast<uint16_t>(win_px_),
                static_cast<uint16_t>(win_px_), 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, vis_id,
                XCB_CW_BACK_PIXMAP | XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL
                    | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP,
                cw_vals);
            xcb_generic_error_t *err = xcb_request_check(conn, ck);
            if (err != nullptr)
            {
                tethrlink::println_stderr( "WARN  ClickFeedback 创建窗口失败 X err={}，点击特效关闭",
                             static_cast<int>(err->error_code));
                free(err);
                pool_ok = false;
                break;
            }

            if (atom_wm_class != XCB_ATOM_NONE)
                xcb_change_property(conn, XCB_PROP_MODE_REPLACE, pw.win, atom_wm_class,
                                    XCB_ATOM_STRING, 8, static_cast<uint32_t>(sizeof(kWmClass)),
                                    kWmClass);
            if (atom_type != XCB_ATOM_NONE && atom_notif_type != XCB_ATOM_NONE)
                xcb_change_property(conn, XCB_PROP_MODE_REPLACE, pw.win, atom_type, XCB_ATOM_ATOM,
                                    32, 1, &atom_notif_type);

            // 鼠标穿透：ShapeInput 置为空区域，且窗口永不接收指针按键事件。
            // 建窗后即设置（map 之前），保证不会出现一帧可点击窗口。
            const xcb_xfixes_region_t empty_reg = xcb_generate_id(conn);
            xcb_xfixes_create_region(conn, empty_reg, 0, nullptr);
            xcb_xfixes_set_window_shape_region(conn, pw.win, XCB_SHAPE_SK_INPUT, 0, 0, empty_reg);
            xcb_xfixes_destroy_region(conn, empty_reg);

            pw.gc = static_cast<xcb_gc_t>(xcb_generate_id(conn));
            xcb_create_gc(conn, pw.gc, pw.win, 0, nullptr);
            pw.surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, win_px_, win_px_);
            pw.cr = cairo_create(pw.surf);
            if (cairo_surface_status(pw.surf) != CAIRO_STATUS_SUCCESS
                || cairo_status(pw.cr) != CAIRO_STATUS_SUCCESS)
            {
                pool_ok = false;
                break;
            }
        }

        if (!pool_ok)
        {
            for (PoolWindow &pw : pool)
            {
                if (pw.cr != nullptr)
                    cairo_destroy(pw.cr);
                if (pw.surf != nullptr)
                    cairo_surface_destroy(pw.surf);
            }
            xcb_disconnect(conn);
            broken_.store(true, std::memory_order_relaxed);
            tethrlink::println_stderr( "WARN  ClickFeedback 池窗口初始化不完整，已关闭");
            return;
        }

        tethrlink::println_stderr(
                     "INFO  Linux 点击/触控特效已就绪（轻量落点提示，池 {} 窗口，鼠标穿透）",
                     kPoolSize);

        std::vector<std::unique_ptr<Effect>> effects;
        std::vector<Command> local_cmds;

        while (!stop_.load(std::memory_order_acquire))
        {
            // poll 无限等待（事件驱动，不占 CPU）：X 连接 / 命令唤醒 eventfd / 动画 timerfd。
            pollfd fds[3]{};
            fds[0].fd = xcb_get_file_descriptor(conn);
            fds[0].events = POLLIN;
            fds[1].fd = wake_fd_;
            fds[1].events = POLLIN;
            fds[2].fd = timer_fd_;
            fds[2].events = POLLIN;

            const int prc = ::poll(fds, 3, -1);
            if (prc < 0)
            {
                if (errno == EINTR)
                    continue;
                tethrlink::println_stderr( "WARN  ClickFeedback poll 失败 errno={}，关闭特效", errno);
                break;
            }

            if ((fds[1].revents & POLLIN) != 0)
                drain_fd(wake_fd_);
            if ((fds[2].revents & POLLIN) != 0)
                drain_fd(timer_fd_);

            // 处理 X 事件（Expose 触发重绘；断连则退出线程并清理）
            while (xcb_generic_event_t *ev = xcb_poll_for_event(conn))
            {
                const uint8_t type = static_cast<uint8_t>(ev->response_type & 0x7FU);
                if (type == XCB_EXPOSE)
                {
                    const auto *exp = reinterpret_cast<const xcb_expose_event_t *>(ev);
                    for (PoolWindow &pw : pool)
                        if (pw.win == exp->window && pw.owner != nullptr)
                            pw.owner->dirty = true;
                }
                else if (type == 0)
                {
                    const auto *err = reinterpret_cast<const xcb_generic_error_t *>(ev);
                    static int err_log_count = 0;
                    if (err_log_count < 5)
                    {
                        ++err_log_count;
                        tethrlink::println_stderr( "WARN  ClickFeedback 收到 X11 错误 code={} major={}",
                                     static_cast<int>(err->error_code),
                                     static_cast<int>(err->major_code));
                    }
                }
                free(ev);
            }
            if (xcb_connection_has_error(conn))
            {
                tethrlink::println_stderr( "WARN  ClickFeedback XWayland 连接断开，关闭点击特效");
                break;
            }

            {
                std::lock_guard<std::mutex> lk(cmd_mu_);
                local_cmds.swap(pending_cmds_);
            }

            const Clock::time_point now = Clock::now();
            for (const Command &c : local_cmds)
            {
                switch (c.kind)
                {
                case CmdKind::TouchDown: {
                    const Rgba accent = system_accent_color();
                    Effect *halo = find_halo(effects, c.slot);
                    if (halo == nullptr)
                    {
                        auto h = std::make_unique<Effect>();
                        h->kind = EffectKind::TouchHalo;
                        h->slot = c.slot;
                        h->color = accent;
                        h->gx = c.gx;
                        h->gy = c.gy;
                        h->started_at = now;
                        h->dirty = true;
                        effects.push_back(std::move(h));
                    }
                    else
                    {
                        halo->color = accent;
                        halo->gx = c.gx;
                        halo->gy = c.gy;
                        halo->started_at = now;
                        halo->dirty = true;
                    }

                    auto rip = std::make_unique<Effect>();
                    rip->kind = EffectKind::RippleDown;
                    rip->color = accent;
                    rip->gx = c.gx;
                    rip->gy = c.gy;
                    rip->started_at = now;
                    rip->dirty = true;
                    effects.push_back(std::move(rip));
                    break;
                }
                case CmdKind::TouchMove: {
                    Effect *halo = find_halo(effects, c.slot);
                    if (halo != nullptr && (halo->gx != c.gx || halo->gy != c.gy))
                    {
                        halo->gx = c.gx;
                        halo->gy = c.gy;
                        halo->dirty = true;
                    }
                    break;
                }
                case CmdKind::TouchUp: {
                    Effect *halo = find_halo(effects, c.slot);
                    if (halo != nullptr)
                    {
                        halo->gx = c.gx;
                        halo->gy = c.gy;
                        halo->dirty = true;
                        halo->releasing = true;
                        const double elapsed = seconds_between(halo->started_at, now);
                        const double hold_left = std::max(0.0, kMinTouchHoldSec - elapsed);
                        halo->release_at = now
                                         + std::chrono::duration_cast<Clock::duration>(
                                               std::chrono::duration<double>(hold_left));
                    }
                    break;
                }
                case CmdKind::TouchCancelSlot: {
                    Effect *halo = find_halo(effects, c.slot);
                    if (halo != nullptr)
                    {
                        halo->releasing = true;
                        halo->release_at = now;
                        halo->dirty = true;
                    }
                    break;
                }
                case CmdKind::ClearTouches: {
                    for (auto &p : effects)
                    {
                        if (p->kind == EffectKind::TouchHalo && !p->releasing)
                        {
                            p->releasing = true;
                            p->release_at = now;
                            p->dirty = true;
                        }
                    }
                    break;
                }
                case CmdKind::MouseClick: {
                    // 按下反馈统一跟随系统强调色（GSettings accent-color，实时读取）
                    auto rip = std::make_unique<Effect>();
                    rip->kind = EffectKind::RippleDown;
                    rip->color = system_accent_color();
                    rip->gx = c.gx;
                    rip->gy = c.gy;
                    rip->started_at = now;
                    rip->dirty = true;
                    effects.push_back(std::move(rip));
                    break;
                }
                }
            }
            local_cmds.clear();

            // 1. 计算结束/存活状态；结束的特效立即解绑并隐藏窗口。
            for (std::size_t i = 0; i < effects.size();)
            {
                Effect &e = *effects[i];
                bool done = false;
                if (e.kind == EffectKind::RippleDown)
                    done = seconds_between(e.started_at, now) >= kDownAnimSec;
                else if (e.releasing && now >= e.release_at)
                    done = seconds_between(e.release_at, now) >= kHaloReleaseSec;

                if (done)
                {
                    erase_effect(conn, effects, i);
                    continue;
                }

                if (e.kind == EffectKind::RippleDown || (e.releasing && now >= e.release_at))
                    e.dirty = true;
                ++i;
            }

            // 扩展屏建立/拆除时根尺寸会变；每轮有特效时刷新一次（无特效时不发请求，保持空闲零开销）。
            if (!effects.empty())
                refresh_root_size();

            // 2. 池窗口绑定：先绑触点光晕，再绑扩散波纹（池满时优先保住触点反馈）。
            for (int pass = 0; pass < 2; ++pass)
            {
                const EffectKind want =
                    (pass == 0) ? EffectKind::TouchHalo : EffectKind::RippleDown;
                for (auto &ep : effects)
                {
                    Effect &e = *ep;
                    if (e.kind != want || e.pool != nullptr)
                        continue;
                    for (PoolWindow &pw : pool)
                    {
                        if (pw.owner != nullptr)
                            continue;
                        pw.owner = &e;
                        e.pool = &pw;
                        e.drawn_gx = e.gx;
                        e.drawn_gy = e.gy;
                        e.dirty = true;

                        const uint32_t pos_vals[] = {
                            static_cast<uint32_t>(to_x_root(e.gx - win_px_ / 2.0, root_w)),
                            static_cast<uint32_t>(to_x_root(e.gy - win_px_ / 2.0, root_h))};
                        xcb_configure_window(conn, pw.win,
                                             XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, pos_vals);
                        if (!pw.mapped)
                        {
                            xcb_map_window(conn, pw.win);
                            const uint32_t stack_vals[] = {XCB_STACK_MODE_ABOVE};
                            xcb_configure_window(conn, pw.win, XCB_CONFIG_WINDOW_STACK_MODE,
                                                 stack_vals);
                            pw.mapped = true;
                        }
                        break;
                    }
                }
            }

            // 3. 位置变化的已绑定窗口平移（不重新 map / 不 restack，避免搅动合成器栈序）。
            for (auto &ep : effects)
            {
                Effect &e = *ep;
                if (e.pool == nullptr)
                    continue;
                if (e.gx != e.drawn_gx || e.gy != e.drawn_gy)
                {
                    const uint32_t pos_vals[] = {
                        static_cast<uint32_t>(to_x_root(e.gx - win_px_ / 2.0, root_w)),
                        static_cast<uint32_t>(to_x_root(e.gy - win_px_ / 2.0, root_h))};
                    xcb_configure_window(conn, e.pool->win,
                                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, pos_vals);
                    e.drawn_gx = e.gx;
                    e.drawn_gy = e.gy;
                    e.dirty = true;
                }
            }

            // 4. 重绘所有脏窗口并一次性 flush 到 X 服务器。
            for (PoolWindow &pw : pool)
            {
                if (pw.owner == nullptr || !pw.owner->dirty)
                    continue;
                render_effect_to_window(pw.cr, pw.surf, win_px_, size_, *pw.owner, now);
                push_surface_to_x(conn, pw);
                pw.owner->dirty = false;
            }
            xcb_flush(conn);

            // 5. 决定 timerfd 下一次触发时间（动画 16ms；驻留光晕等最近 deadline；纯静止不武装）。
            bool needs_frame_tick = false;
            Clock::time_point nearest_deadline{};
            bool has_deadline = false;
            for (const auto &ep : effects)
            {
                const Effect &e = *ep;
                if (e.kind == EffectKind::RippleDown || (e.releasing && now >= e.release_at))
                    needs_frame_tick = true;
                else if (e.releasing)
                {
                    if (!has_deadline || e.release_at < nearest_deadline)
                    {
                        nearest_deadline = e.release_at;
                        has_deadline = true;
                    }
                }
            }

            itimerspec its{};
            if (needs_frame_tick)
            {
                its.it_value.tv_nsec = kFrameStepNs;
            }
            else if (has_deadline)
            {
                auto ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(nearest_deadline - now)
                        .count();
                ns = std::max<std::int64_t>(ns, 1'000'000);
                its.it_value.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
                its.it_value.tv_nsec = static_cast<long>(ns % 1'000'000'000);
            }
            // its 全零即撤防 timerfd：手指按住不动与完全空闲时都是 0 定时器唤醒。
            (void)::timerfd_settime(timer_fd_, 0, &its, nullptr);
        }

        // 退出前解绑并取消映射，随后断开 X 连接（服务端自动回收全部窗口/GC/colormap）。
        for (PoolWindow &pw : pool)
            detach_pool_window(conn, pw);
        for (PoolWindow &pw : pool)
        {
            if (pw.cr != nullptr)
                cairo_destroy(pw.cr);
            if (pw.surf != nullptr)
                cairo_surface_destroy(pw.surf);
        }
        xcb_disconnect(conn);
        broken_.store(true, std::memory_order_relaxed);
    }

    ClickFeedback::ClickFeedback() : impl_(std::make_unique<Impl>()) {}

    ClickFeedback::~ClickFeedback() = default;

    auto ClickFeedback::enabled() noexcept -> bool
    {
        static const bool on = [] {
            const char *v = ::getenv("TETHRLINK_CLICK_FX");
            if (v == nullptr)
                return true;
            return std::strcmp(v, "0") != 0 && std::strcmp(v, "false") != 0
                && std::strcmp(v, "off") != 0;
        }();
        return on;
    }

    auto ClickFeedback::instance() -> ClickFeedback &
    {
        static ClickFeedback inst;
        return inst;
    }

    void ClickFeedback::touch_down(std::uint8_t slot, double gx, double gy) noexcept
    {
        if (!std::isfinite(gx) || !std::isfinite(gy))
            return;
        impl_->push(Command{.kind = CmdKind::TouchDown, .slot = slot, .gx = gx, .gy = gy});
    }

    void ClickFeedback::touch_move(std::uint8_t slot, double gx, double gy) noexcept
    {
        if (!std::isfinite(gx) || !std::isfinite(gy))
            return;
        impl_->push(Command{.kind = CmdKind::TouchMove, .slot = slot, .gx = gx, .gy = gy});
    }

    void ClickFeedback::touch_up(std::uint8_t slot, double gx, double gy) noexcept
    {
        if (!std::isfinite(gx) || !std::isfinite(gy))
            return;
        impl_->push(Command{.kind = CmdKind::TouchUp, .slot = slot, .gx = gx, .gy = gy});
    }

    void ClickFeedback::touch_cancel_slot(std::uint8_t slot) noexcept
    {
        impl_->push(Command{.kind = CmdKind::TouchCancelSlot, .slot = slot});
    }

    void ClickFeedback::clear_touches() noexcept
    {
        impl_->push(Command{.kind = CmdKind::ClearTouches});
    }

    void ClickFeedback::mouse_click(std::uint16_t evdev_code, double gx, double gy) noexcept
    {
        if (!std::isfinite(gx) || !std::isfinite(gy))
            return;
        impl_->push(Command{.kind = CmdKind::MouseClick, .evdev = evdev_code, .gx = gx, .gy = gy});
    }

}  // namespace tethrlink::rd
