#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include <te/sbe/message_header.h>
#include <te/sbe/status.h>

namespace te::sbe {

template <typename Route>
concept RouteLike = requires {
    { Route::kSchemaId } -> std::convertible_to<std::uint16_t>;
    { Route::kTemplateId } -> std::convertible_to<std::uint16_t>;
    typename Route::HandlerType;
} && std::same_as<std::remove_cvref_t<decltype(Route::kSchemaId)>, std::uint16_t> &&
    std::same_as<std::remove_cvref_t<decltype(Route::kTemplateId)>, std::uint16_t>;

template <std::uint16_t SchemaId, std::uint16_t TemplateId, typename Handler>
struct HandlerRoute {
    using HandlerType = std::decay_t<Handler>;

    static constexpr std::uint16_t kSchemaId = SchemaId;
    static constexpr std::uint16_t kTemplateId = TemplateId;

    HandlerType handler;
};

template <std::uint16_t SchemaId, std::uint16_t TemplateId, typename Handler>
[[nodiscard]] constexpr HandlerRoute<SchemaId, TemplateId, std::decay_t<Handler>>
MakeRoute(Handler&& handler) noexcept(
    std::is_nothrow_constructible_v<std::decay_t<Handler>, Handler&&>) {
    return HandlerRoute<SchemaId, TemplateId, std::decay_t<Handler>>{
        std::forward<Handler>(handler)};
}

namespace detail {

template <RouteLike Left, RouteLike Right>
[[nodiscard]] constexpr bool SameRouteKey() noexcept {
    return Left::kSchemaId == Right::kSchemaId &&
           Left::kTemplateId == Right::kTemplateId;
}

template <RouteLike First, RouteLike... Rest>
[[nodiscard]] constexpr bool RoutesUniqueImpl() noexcept {
    if constexpr (sizeof...(Rest) == 0) {
        return true;
    } else {
        return !(SameRouteKey<First, Rest>() || ...) && RoutesUniqueImpl<Rest...>();
    }
}

template <typename Handler>
[[nodiscard]] CodecStatus InvokeHandler(Handler&& handler,
                                        const MessageHeader& header,
                                        std::span<const std::byte> body) noexcept {
    using Result = std::invoke_result_t<Handler&&, const MessageHeader&,
                                        std::span<const std::byte>>;
    if constexpr (std::is_void_v<Result>) {
        static_cast<void>(std::forward<Handler>(handler)(header, body));
        return CodecStatus::kOk;
    } else {
        static_assert(std::is_convertible_v<Result, CodecStatus>,
                      "Handler must return void or a type convertible to CodecStatus");
        return static_cast<CodecStatus>(std::forward<Handler>(handler)(header, body));
    }
}

}  // namespace detail

template <RouteLike... Routes>
[[nodiscard]] constexpr bool RoutesUnique() noexcept {
    if constexpr (sizeof...(Routes) == 0) {
        return true;
    } else {
        return detail::RoutesUniqueImpl<Routes...>();
    }
}

// Dispatches a message to a unique (schema_id, template_id) route chosen at compile time.
// Unmatched messages with a known schema_id yield kTemplateMismatch; completely unknown
// messages yield kSchemaMismatch, unless an on_unknown handler is supplied.
template <Endianness Order = Endianness::kLittle, typename... Routes>
class TemplateDispatcher {
public:
    static_assert((RouteLike<Routes> && ...),
                  "TemplateDispatcher requires HandlerRoute-like route types");
    static_assert(RoutesUnique<Routes...>(),
                  "TemplateDispatcher routes must have unique (schema_id, template_id) pairs");

    static constexpr Endianness kOrder = Order;
    static constexpr std::size_t kRouteCount = sizeof...(Routes);
    static constexpr bool kRoutesUnique = RoutesUnique<Routes...>();

    constexpr explicit TemplateDispatcher(Routes... routes) noexcept(
        (std::is_nothrow_move_constructible_v<Routes> && ...))
        : routes_(std::move(routes)...) {}

    [[nodiscard]] CodecStatus Dispatch(const MessageHeader& header,
                                       std::span<const std::byte> body) const noexcept {
        CodecStatus status = CodecStatus::kOk;
        if (TryDispatch<0>(header, body, &status)) {
            return status;
        }
        return DefaultUnmatchedStatus(header);
    }

    template <typename UnknownHandler>
    [[nodiscard]] CodecStatus Dispatch(const MessageHeader& header,
                                       std::span<const std::byte> body,
                                       UnknownHandler&& on_unknown) const noexcept {
        CodecStatus status = CodecStatus::kOk;
        if (TryDispatch<0>(header, body, &status)) {
            return status;
        }
        return detail::InvokeHandler(std::forward<UnknownHandler>(on_unknown), header, body);
    }

    [[nodiscard]] CodecStatus DispatchFrame(std::span<const std::byte> frame) const noexcept {
        MessageHeader header{};
        const CodecStatus status = DecodeMessageHeader<Order>(frame, &header);
        if (status != CodecStatus::kOk) {
            return status;
        }
        return Dispatch(header, frame.subspan(MessageHeader::kEncodedBytes));
    }

    template <typename UnknownHandler>
    [[nodiscard]] CodecStatus DispatchFrame(std::span<const std::byte> frame,
                                            UnknownHandler&& on_unknown) const noexcept {
        MessageHeader header{};
        const CodecStatus status = DecodeMessageHeader<Order>(frame, &header);
        if (status != CodecStatus::kOk) {
            return status;
        }
        return Dispatch(header, frame.subspan(MessageHeader::kEncodedBytes),
                        std::forward<UnknownHandler>(on_unknown));
    }

private:
    template <std::size_t I>
    [[nodiscard]] bool TryDispatch(const MessageHeader& header,
                                   std::span<const std::byte> body,
                                   CodecStatus* out) const noexcept {
        if constexpr (I >= sizeof...(Routes)) {
            return false;
        } else {
            using Route = std::tuple_element_t<I, std::tuple<Routes...>>;
            const Route& route = std::get<I>(routes_);
            if (header.schema_id == Route::kSchemaId &&
                header.template_id == Route::kTemplateId) {
                *out = detail::InvokeHandler(route.handler, header, body);
                return true;
            }
            return TryDispatch<I + 1>(header, body, out);
        }
    }

    [[nodiscard]] CodecStatus DefaultUnmatchedStatus(const MessageHeader& header) const noexcept {
        if constexpr (sizeof...(Routes) == 0) {
            return CodecStatus::kSchemaMismatch;
        } else {
            const bool schema_matches =
                ((header.schema_id == Routes::kSchemaId) || ...);
            return schema_matches ? CodecStatus::kTemplateMismatch
                                  : CodecStatus::kSchemaMismatch;
        }
    }

    std::tuple<Routes...> routes_;
};

template <Endianness Order = Endianness::kLittle, typename... Routes>
[[nodiscard]] constexpr TemplateDispatcher<Order, std::decay_t<Routes>...> MakeDispatcher(
    Routes&&... routes) noexcept(
    (std::is_nothrow_constructible_v<std::decay_t<Routes>, Routes&&> && ...)) {
    return TemplateDispatcher<Order, std::decay_t<Routes>...>{
        std::forward<Routes>(routes)...};
}

}  // namespace te::sbe
