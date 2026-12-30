#pragma once

#include <concepts>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace pse/*personal standard extensions*/
{
    namespace detail
    {
        /** @brief 占位空类型，用来在 union 里替代 void（C++ 不允许 union 直接放 void） */
        struct Unit
        {
            friend constexpr bool operator==(Unit, Unit) noexcept = default;
        };

        /** @brief 判断目标槽位能否用 Args... 构造：void 只允许 0 参，非 void 按常规构造检查 */
        template <typename Slot, typename... Args>
        concept constructible_slot =
            (std::is_void_v<Slot> && sizeof...(Args) == 0) ||
            (!std::is_void_v<Slot> && std::constructible_from<Slot, Args...>);

        template <typename T>
        struct is_result : std::false_type {};

        template <typename OkT, typename ErrT>
        inline constexpr bool kTrivialDtor =
            std::is_trivially_destructible_v<OkT> && std::is_trivially_destructible_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kTrivialCopyCtor =
            std::is_trivially_copy_constructible_v<OkT> &&
            std::is_trivially_copy_constructible_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kCanCopyCtor =
            std::is_copy_constructible_v<OkT> && std::is_copy_constructible_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kTrivialMoveCtor =
            std::is_trivially_move_constructible_v<OkT> &&
            std::is_trivially_move_constructible_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kCanMoveCtor =
            std::is_move_constructible_v<OkT> && std::is_move_constructible_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kTrivialCopyAssign =
            kTrivialDtor<OkT, ErrT> && kTrivialCopyCtor<OkT, ErrT> &&
            std::is_trivially_copy_assignable_v<OkT> && std::is_trivially_copy_assignable_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kCanCopyAssign =
            kCanCopyCtor<OkT, ErrT> &&
            std::is_copy_assignable_v<OkT> && std::is_copy_assignable_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kTrivialMoveAssign =
            kTrivialDtor<OkT, ErrT> && kTrivialMoveCtor<OkT, ErrT> &&
            std::is_trivially_move_assignable_v<OkT> && std::is_trivially_move_assignable_v<ErrT>;

        template <typename OkT, typename ErrT>
        inline constexpr bool kCanMoveAssign =
            kCanMoveCtor<OkT, ErrT> &&
            std::is_move_assignable_v<OkT> && std::is_move_assignable_v<ErrT>;

        /**
         * @brief 极简参数包（替代 std::tuple）
         * @details 让 pse::ok(a, b) / pse::err(code, msg) 能暂存任意多个参数，
         *          再转发给目标 Result 的构造，同时不引入 <tuple> 头文件
         */
        template <std::size_t Index, typename T>
        struct PackLeaf
        {
            T value;
        };

        template <typename Seq, typename... Args>
        struct PackImpl;

        template <std::size_t... Is, typename... Args>
        struct PackImpl<std::index_sequence<Is...>, Args...> : PackLeaf<Is, Args>...
        {
            constexpr PackImpl() requires (sizeof...(Args) == 0) = default;

            template <typename... UArgs>
                requires (sizeof...(UArgs) == sizeof...(Args) && sizeof...(UArgs) > 0)
            constexpr explicit PackImpl(UArgs &&...values)
                : PackLeaf<Is, Args>{std::forward<UArgs>(values)}...
            {
            }
        };

        template <typename... Args>
        using Pack = PackImpl<std::index_sequence_for<Args...>, Args...>;

        template <std::size_t Index, typename T>
        constexpr T &pack_get(PackLeaf<Index, T> &leaf) noexcept { return leaf.value; }

        template <std::size_t Index, typename T>
        constexpr const T &pack_get(const PackLeaf<Index, T> &leaf) noexcept { return leaf.value; }

        template <std::size_t Index, typename T>
        constexpr T &&pack_get(PackLeaf<Index, T> &&leaf) noexcept
        {
            return static_cast<T &&>(leaf.value);
        }

        /**
         * @brief Result 底层存储：union + bool
         * @details
         * - 替代 std::variant，避免引入异常（std::bad_variant_access）和跳转表
         * - 当 T 和 E 都是平凡类型时，自动退化为平凡拷贝/移动/析构，可直接走寄存器返回
         * - 当 T 或 E 包含非平凡类型（RAII/只移对象等）时，用 placement new 和显式析构管理生命周期
         */
        template <typename ValueType, typename ErrorType>
        struct Storage
        {
            using OkT  = std::conditional_t<std::is_void_v<ValueType>, Unit, ValueType>;
            using ErrT = std::conditional_t<std::is_void_v<ErrorType>, Unit, ErrorType>;

            union
            {
                Unit empty_;
                OkT  val_;
                ErrT err_;
            };
            bool has_value_;

            template <typename... Args>
            constexpr explicit Storage(std::in_place_index_t<0>, Args &&...args)
                noexcept(std::is_nothrow_constructible_v<OkT, Args...>)
                : val_(std::forward<Args>(args)...), has_value_(true)
            {
            }

            template <typename... Args>
            constexpr explicit Storage(std::in_place_index_t<1>, Args &&...args)
                noexcept(std::is_nothrow_constructible_v<ErrT, Args...>)
                : err_(std::forward<Args>(args)...), has_value_(false)
            {
            }

            constexpr ~Storage() requires (kTrivialDtor<OkT, ErrT>) = default;

            constexpr ~Storage()
            {
                if (has_value_)
                    val_.~OkT();
                else
                    err_.~ErrT();
            }

            constexpr Storage(const Storage &) requires (kTrivialCopyCtor<OkT, ErrT>) = default;

            Storage(const Storage &) requires (!kCanCopyCtor<OkT, ErrT>) = delete;

            Storage(const Storage &other)
                noexcept(std::is_nothrow_copy_constructible_v<OkT> &&
                         std::is_nothrow_copy_constructible_v<ErrT>)
                requires (kCanCopyCtor<OkT, ErrT> && !kTrivialCopyCtor<OkT, ErrT>)
                : empty_{}, has_value_(other.has_value_)
            {
                if (has_value_)
                    ::new (static_cast<void *>(&val_)) OkT(other.val_);
                else
                    ::new (static_cast<void *>(&err_)) ErrT(other.err_);
            }

            constexpr Storage(Storage &&) requires (kTrivialMoveCtor<OkT, ErrT>) = default;

            Storage(Storage &&) requires (!kCanMoveCtor<OkT, ErrT>) = delete;

            Storage(Storage &&other)
                noexcept(std::is_nothrow_move_constructible_v<OkT> &&
                         std::is_nothrow_move_constructible_v<ErrT>)
                requires (kCanMoveCtor<OkT, ErrT> && !kTrivialMoveCtor<OkT, ErrT>)
                : empty_{}, has_value_(other.has_value_)
            {
                if (has_value_)
                    ::new (static_cast<void *>(&val_)) OkT(std::move(other.val_));
                else
                    ::new (static_cast<void *>(&err_)) ErrT(std::move(other.err_));
            }

            constexpr Storage &operator=(const Storage &)
                requires (kTrivialCopyAssign<OkT, ErrT>) = default;

            Storage &operator=(const Storage &)
                requires (!kCanCopyAssign<OkT, ErrT>) = delete;

            Storage &operator=(const Storage &other)
                noexcept(std::is_nothrow_copy_assignable_v<OkT> &&
                         std::is_nothrow_copy_assignable_v<ErrT> &&
                         std::is_nothrow_copy_constructible_v<OkT> &&
                         std::is_nothrow_copy_constructible_v<ErrT>)
                requires (kCanCopyAssign<OkT, ErrT> && !kTrivialCopyAssign<OkT, ErrT>)
            {
                if (this == &other)
                    return *this;

                if (has_value_ && other.has_value_)
                {
                    val_ = other.val_;
                }
                else if (!has_value_ && !other.has_value_)
                {
                    err_ = other.err_;
                }
                else if (has_value_)
                {
                    val_.~OkT();
                    ::new (static_cast<void *>(&err_)) ErrT(other.err_);
                    has_value_ = false;
                }
                else
                {
                    err_.~ErrT();
                    ::new (static_cast<void *>(&val_)) OkT(other.val_);
                    has_value_ = true;
                }
                return *this;
            }

            constexpr Storage &operator=(Storage &&)
                requires (kTrivialMoveAssign<OkT, ErrT>) = default;

            Storage &operator=(Storage &&)
                requires (!kCanMoveAssign<OkT, ErrT>) = delete;

            Storage &operator=(Storage &&other)
                noexcept(std::is_nothrow_move_assignable_v<OkT> &&
                         std::is_nothrow_move_assignable_v<ErrT> &&
                         std::is_nothrow_move_constructible_v<OkT> &&
                         std::is_nothrow_move_constructible_v<ErrT>)
                requires (kCanMoveAssign<OkT, ErrT> && !kTrivialMoveAssign<OkT, ErrT>)
            {
                if (this == &other)
                    return *this;

                if (has_value_ && other.has_value_)
                {
                    val_ = std::move(other.val_);
                }
                else if (!has_value_ && !other.has_value_)
                {
                    err_ = std::move(other.err_);
                }
                else if (has_value_)
                {
                    val_.~OkT();
                    ::new (static_cast<void *>(&err_)) ErrT(std::move(other.err_));
                    has_value_ = false;
                }
                else
                {
                    err_.~ErrT();
                    ::new (static_cast<void *>(&val_)) OkT(std::move(other.val_));
                    has_value_ = true;
                }
                return *this;
            }
        };
    }

    /**
     * @brief 成功值临时包装，用于 return pse::Ok(...) 或 return pse::ok(...)
     * @details 不绑定具体错误类型，返回时由编译器隐式转换成目标 Result<T, E>
     */
    template <typename... Args>
    struct Ok
    {
        detail::Pack<Args...> args_;

        constexpr Ok() requires (sizeof...(Args) == 0) = default;

        template <typename... UArgs>
            requires (sizeof...(UArgs) == sizeof...(Args) && sizeof...(UArgs) > 0 &&
                      !(sizeof...(UArgs) == 1 &&
                        (std::same_as<std::remove_cvref_t<UArgs>, Ok> && ...)))
        constexpr explicit Ok(UArgs &&...values)
            : args_(std::forward<UArgs>(values)...)
        {
        }
    };

    /**
     * @brief 错误值临时包装，用于 return pse::Err(...) 或 return pse::err(...)
     * @details 不绑定具体成功类型，返回时由编译器隐式转换成目标 Result<T, E>
     */
    template <typename... Args>
    struct Err
    {
        detail::Pack<Args...> args_;

        constexpr Err() requires (sizeof...(Args) == 0) = default;

        template <typename... UArgs>
            requires (sizeof...(UArgs) == sizeof...(Args) && sizeof...(UArgs) > 0 &&
                      !(sizeof...(UArgs) == 1 &&
                        (std::same_as<std::remove_cvref_t<UArgs>, Err> && ...)))
        constexpr explicit Err(UArgs &&...values)
            : args_(std::forward<UArgs>(values)...)
        {
        }
    };

    template <typename... Args>
    Ok(Args &&...) -> Ok<std::decay_t<Args>...>;

    Ok() -> Ok<>;

    template <typename... Args>
    Err(Args &&...) -> Err<std::decay_t<Args>...>;

    Err() -> Err<>;

    /** @brief 构造成功分支包装，支持 0 参（对应 Result<void, E>）、单参或多参转发 */
    template <typename... Args>
    [[nodiscard]] constexpr auto ok(Args &&...args)
    {
        return Ok<std::decay_t<Args>...>(std::forward<Args>(args)...);
    }

    /** @brief 构造失败分支包装，支持 0 参、单参或多参转发 */
    template <typename... Args>
    [[nodiscard]] constexpr auto err(Args &&...args)
    {
        return Err<std::decay_t<Args>...>(std::forward<Args>(args)...);
    }

    /**
     * @brief Rust 风格的返回值容器：要么持有成功值 ValueType，要么持有错误 ErrorType
     * @details
     * - 纯模板、零堆分配、无异常、无 RTTI，适用于嵌入式 / 裸机 / RTOS
     * - ValueType 和 ErrorType 可以是任意类型（支持 void，也支持两者类型相同）
     * - 函数返回时直接写 return pse::ok(...) / return pse::err(...)，不用重复写 Result<T, E>
     * @note [[nodiscard]] 防止调用方忘记检查返回值
     */
    template <typename ValueType, typename ErrorType>
    class [[nodiscard]] Result
    {
        using storage_type     = detail::Storage<ValueType, ErrorType>;
        using ok_storage_type  = typename storage_type::OkT;
        using err_storage_type = typename storage_type::ErrT;

    public:
        using value_type = ValueType;
        using error_type = ErrorType;

        /** @brief 从 pse::ok(...) 隐式构造成功结果 */
        template <typename... Args>
            requires detail::constructible_slot<ValueType, Args &&...>
        constexpr Result(Ok<Args...> &&ok_val)
            noexcept(std::is_nothrow_constructible_v<ok_storage_type, Args &&...>)
            : Result(std::in_place_index<0>, std::move(ok_val.args_),
                     std::index_sequence_for<Args...>{})
        {
        }

        template <typename... Args>
            requires detail::constructible_slot<ValueType, const Args &...>
        constexpr Result(const Ok<Args...> &ok_val)
            noexcept(std::is_nothrow_constructible_v<ok_storage_type, const Args &...>)
            : Result(std::in_place_index<0>, ok_val.args_,
                     std::index_sequence_for<Args...>{})
        {
        }

        /** @brief 从 pse::err(...) 隐式构造失败结果 */
        template <typename... Args>
            requires detail::constructible_slot<ErrorType, Args &&...>
        constexpr Result(Err<Args...> &&err_val)
            noexcept(std::is_nothrow_constructible_v<err_storage_type, Args &&...>)
            : Result(std::in_place_index<1>, std::move(err_val.args_),
                     std::index_sequence_for<Args...>{})
        {
        }

        template <typename... Args>
            requires detail::constructible_slot<ErrorType, const Args &...>
        constexpr Result(const Err<Args...> &err_val)
            noexcept(std::is_nothrow_constructible_v<err_storage_type, const Args &...>)
            : Result(std::in_place_index<1>, err_val.args_,
                     std::index_sequence_for<Args...>{})
        {
        }

        /** @brief 原地构造成功结果，适合配合 auto 声明或构造不可移动类型 */
        template <typename... Args>
            requires detail::constructible_slot<ValueType, Args &&...>
        [[nodiscard]] static constexpr Result ok(Args &&...args)
            noexcept(std::is_nothrow_constructible_v<ok_storage_type, Args &&...>)
        {
            return Result(std::in_place_index<0>, std::forward<Args>(args)...);
        }

        /** @brief 原地构造失败结果，适合配合 auto 声明或构造不可移动类型 */
        template <typename... Args>
            requires detail::constructible_slot<ErrorType, Args &&...>
        [[nodiscard]] static constexpr Result err(Args &&...args)
            noexcept(std::is_nothrow_constructible_v<err_storage_type, Args &&...>)
        {
            return Result(std::in_place_index<1>, std::forward<Args>(args)...);
        }

        /** @brief 是否为成功状态 */
        [[nodiscard]] constexpr bool is_ok() const noexcept { return storage_.has_value_; }
        /** @brief 是否为失败状态 */
        [[nodiscard]] constexpr bool is_err() const noexcept { return !storage_.has_value_; }
        /** @brief 支持直接 if (res) 判断是否成功 */
        [[nodiscard]] constexpr explicit operator bool() const noexcept { return is_ok(); }

        /**
         * @brief 取出成功值（仅 ValueType 非 void 时可用）
         * @note 调用前必须先确认 is_ok()；不做异常检查以保证零开销
         */
        constexpr ok_storage_type &value() & noexcept
            requires (!std::is_void_v<ValueType>) { return storage_.val_; }
        constexpr const ok_storage_type &value() const & noexcept
            requires (!std::is_void_v<ValueType>) { return storage_.val_; }
        constexpr ok_storage_type &&value() && noexcept
            requires (!std::is_void_v<ValueType>) { return std::move(storage_.val_); }
        constexpr const ok_storage_type &&value() const && noexcept
            requires (!std::is_void_v<ValueType>) { return std::move(storage_.val_); }

        /** @brief 解引用取成功值，等价于 value() */
        constexpr ok_storage_type &operator*() & noexcept
            requires (!std::is_void_v<ValueType>) { return storage_.val_; }
        constexpr const ok_storage_type &operator*() const & noexcept
            requires (!std::is_void_v<ValueType>) { return storage_.val_; }
        constexpr ok_storage_type &&operator*() && noexcept
            requires (!std::is_void_v<ValueType>) { return std::move(storage_.val_); }
        constexpr const ok_storage_type &&operator*() const && noexcept
            requires (!std::is_void_v<ValueType>) { return std::move(storage_.val_); }

        /** @brief 成员访问成功值，如 res->field */
        constexpr ok_storage_type *operator->() noexcept
            requires (!std::is_void_v<ValueType>) { return &storage_.val_; }
        constexpr const ok_storage_type *operator->() const noexcept
            requires (!std::is_void_v<ValueType>) { return &storage_.val_; }

        /** @brief 成功时返回值，失败时返回 fallback 默认值 */
        template <typename U>
            requires (!std::is_void_v<ValueType> && std::convertible_to<U &&, ValueType>)
        [[nodiscard]] constexpr ValueType value_or(U &&fallback) const &
        {
            return is_ok() ? storage_.val_ : static_cast<ValueType>(std::forward<U>(fallback));
        }

        template <typename U>
            requires (!std::is_void_v<ValueType> && std::convertible_to<U &&, ValueType>)
        [[nodiscard]] constexpr ValueType value_or(U &&fallback) &&
        {
            return is_ok() ? std::move(storage_.val_)
                           : static_cast<ValueType>(std::forward<U>(fallback));
        }

        /**
         * @brief 取出错误值（仅 ErrorType 非 void 时可用）
         * @note 调用前必须先确认 is_err()；不做异常检查以保证零开销
         */
        constexpr err_storage_type &error() & noexcept
            requires (!std::is_void_v<ErrorType>) { return storage_.err_; }
        constexpr const err_storage_type &error() const & noexcept
            requires (!std::is_void_v<ErrorType>) { return storage_.err_; }
        constexpr err_storage_type &&error() && noexcept
            requires (!std::is_void_v<ErrorType>) { return std::move(storage_.err_); }
        constexpr const err_storage_type &&error() const && noexcept
            requires (!std::is_void_v<ErrorType>) { return std::move(storage_.err_); }

        /**
         * @brief 成功时用 func 变换值，失败时原样透传错误
         * @details Result<T, E> -> Result<U, E>（回调通过模板直接内联，无 std::function 开销）
         */
        template <typename F>
        constexpr auto map(F &&func) const &
        {
            return map_impl(*this, std::forward<F>(func));
        }

        template <typename F>
        constexpr auto map(F &&func) &&
        {
            return map_impl(std::move(*this), std::forward<F>(func));
        }

        /**
         * @brief 失败时用 func 变换错误，成功时原样透传值
         * @details Result<T, E> -> Result<T, G>
         */
        template <typename F>
        constexpr auto map_err(F &&func) const &
        {
            return map_err_impl(*this, std::forward<F>(func));
        }

        template <typename F>
        constexpr auto map_err(F &&func) &&
        {
            return map_err_impl(std::move(*this), std::forward<F>(func));
        }

        /**
         * @brief 成功时串联下一个返回 Result<U, E> 的步骤，失败时短路透传错误
         */
        template <typename F>
        constexpr auto and_then(F &&func) const &
        {
            return and_then_impl(*this, std::forward<F>(func));
        }

        template <typename F>
        constexpr auto and_then(F &&func) &&
        {
            return and_then_impl(std::move(*this), std::forward<F>(func));
        }

        /**
         * @brief 失败时用 func 尝试恢复（返回 Result<T, G>），成功时原样保留值
         */
        template <typename F>
        constexpr auto or_else(F &&func) const &
        {
            return or_else_impl(*this, std::forward<F>(func));
        }

        template <typename F>
        constexpr auto or_else(F &&func) &&
        {
            return or_else_impl(std::move(*this), std::forward<F>(func));
        }

        friend constexpr bool operator==(const Result &lhs, const Result &rhs)
            requires (std::equality_comparable<ok_storage_type> &&
                      std::equality_comparable<err_storage_type>)
        {
            if (lhs.is_ok() != rhs.is_ok())
                return false;
            return lhs.is_ok() ? (lhs.storage_.val_ == rhs.storage_.val_)
                               : (lhs.storage_.err_ == rhs.storage_.err_);
        }

    private:
        template <std::size_t Index, typename... Arguments>
        constexpr Result(std::in_place_index_t<Index> index, Arguments &&...arguments)
            : storage_(index, std::forward<Arguments>(arguments)...)
        {
        }

        template <std::size_t Index, typename PackType, std::size_t... Is>
        constexpr Result(std::in_place_index_t<Index> index, PackType &&pack,
                         std::index_sequence<Is...>)
            : storage_(index, detail::pack_get<Is>(std::forward<PackType>(pack))...)
        {
        }

        template <typename Self, typename F>
        static constexpr auto map_impl(Self &&self, F &&func)
        {
            if constexpr (std::is_void_v<ValueType>)
            {
                using U   = std::remove_cvref_t<decltype(std::forward<F>(func)())>;
                using Out = Result<U, ErrorType>;

                if (self.is_err())
                {
                    if constexpr (std::is_void_v<ErrorType>)
                        return Out::err();
                    else
                        return Out::err(std::forward<Self>(self).error());
                }

                if constexpr (std::is_void_v<U>)
                {
                    std::forward<F>(func)();
                    return Out::ok();
                }
                else
                {
                    return Out::ok(std::forward<F>(func)());
                }
            }
            else
            {
                using U = std::remove_cvref_t<
                    decltype(std::forward<F>(func)(std::forward<Self>(self).value()))>;
                using Out = Result<U, ErrorType>;

                if (self.is_err())
                {
                    if constexpr (std::is_void_v<ErrorType>)
                        return Out::err();
                    else
                        return Out::err(std::forward<Self>(self).error());
                }

                if constexpr (std::is_void_v<U>)
                {
                    std::forward<F>(func)(std::forward<Self>(self).value());
                    return Out::ok();
                }
                else
                {
                    return Out::ok(std::forward<F>(func)(std::forward<Self>(self).value()));
                }
            }
        }

        template <typename Self, typename F>
        static constexpr auto map_err_impl(Self &&self, F &&func)
        {
            if constexpr (std::is_void_v<ErrorType>)
            {
                using G   = std::remove_cvref_t<decltype(std::forward<F>(func)())>;
                using Out = Result<ValueType, G>;

                if (self.is_ok())
                {
                    if constexpr (std::is_void_v<ValueType>)
                        return Out::ok();
                    else
                        return Out::ok(std::forward<Self>(self).value());
                }

                if constexpr (std::is_void_v<G>)
                {
                    std::forward<F>(func)();
                    return Out::err();
                }
                else
                {
                    return Out::err(std::forward<F>(func)());
                }
            }
            else
            {
                using G = std::remove_cvref_t<
                    decltype(std::forward<F>(func)(std::forward<Self>(self).error()))>;
                using Out = Result<ValueType, G>;

                if (self.is_ok())
                {
                    if constexpr (std::is_void_v<ValueType>)
                        return Out::ok();
                    else
                        return Out::ok(std::forward<Self>(self).value());
                }

                if constexpr (std::is_void_v<G>)
                {
                    std::forward<F>(func)(std::forward<Self>(self).error());
                    return Out::err();
                }
                else
                {
                    return Out::err(std::forward<F>(func)(std::forward<Self>(self).error()));
                }
            }
        }

        template <typename Self, typename F>
        static constexpr auto and_then_impl(Self &&self, F &&func)
        {
            if constexpr (std::is_void_v<ValueType>)
            {
                using Out = std::remove_cvref_t<decltype(std::forward<F>(func)())>;
                static_assert(detail::is_result<Out>::value,
                              "and_then callback must return a Result");
                static_assert(std::same_as<typename Out::error_type, ErrorType>,
                              "and_then callback must preserve ErrorType");

                if (self.is_err())
                {
                    if constexpr (std::is_void_v<ErrorType>)
                        return Out::err();
                    else
                        return Out::err(std::forward<Self>(self).error());
                }
                return std::forward<F>(func)();
            }
            else
            {
                using Out = std::remove_cvref_t<
                    decltype(std::forward<F>(func)(std::forward<Self>(self).value()))>;
                static_assert(detail::is_result<Out>::value,
                              "and_then callback must return a Result");
                static_assert(std::same_as<typename Out::error_type, ErrorType>,
                              "and_then callback must preserve ErrorType");

                if (self.is_err())
                {
                    if constexpr (std::is_void_v<ErrorType>)
                        return Out::err();
                    else
                        return Out::err(std::forward<Self>(self).error());
                }
                return std::forward<F>(func)(std::forward<Self>(self).value());
            }
        }

        template <typename Self, typename F>
        static constexpr auto or_else_impl(Self &&self, F &&func)
        {
            if constexpr (std::is_void_v<ErrorType>)
            {
                using Out = std::remove_cvref_t<decltype(std::forward<F>(func)())>;
                static_assert(detail::is_result<Out>::value,
                              "or_else callback must return a Result");
                static_assert(std::same_as<typename Out::value_type, ValueType>,
                              "or_else callback must preserve ValueType");

                if (self.is_ok())
                {
                    if constexpr (std::is_void_v<ValueType>)
                        return Out::ok();
                    else
                        return Out::ok(std::forward<Self>(self).value());
                }
                return std::forward<F>(func)();
            }
            else
            {
                using Out = std::remove_cvref_t<
                    decltype(std::forward<F>(func)(std::forward<Self>(self).error()))>;
                static_assert(detail::is_result<Out>::value,
                              "or_else callback must return a Result");
                static_assert(std::same_as<typename Out::value_type, ValueType>,
                              "or_else callback must preserve ValueType");

                if (self.is_ok())
                {
                    if constexpr (std::is_void_v<ValueType>)
                        return Out::ok();
                    else
                        return Out::ok(std::forward<Self>(self).value());
                }
                return std::forward<F>(func)(std::forward<Self>(self).error());
            }
        }

        storage_type storage_;
    };

    namespace detail
    {
        template <typename T, typename E>
        struct is_result<Result<T, E>> : std::true_type {};
    }
}
