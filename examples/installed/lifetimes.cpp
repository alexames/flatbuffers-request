// Compile-time checks against installed headers, including const owners.
#include <array>
#include <concepts>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "fbrequest/FlatbufferRequest.hpp"

namespace {
using namespace fbrequest;
static_assert(std::same_as<decltype(resolvePath(
                               std::declval<const reflection::Schema&>(), "x")),
                           std::expected<Path, Error>>);
static_assert(std::same_as<decltype(std::declval<const Path&>().append("x")),
                           std::expected<Path, Error>>);

static_assert(std::is_same_v<decltype(split("delete x")),
                             std::expected<RequestParts, Error>>);
static_assert(std::is_same_v<decltype(Request::fromBytes(ByteBuffer{})),
                             std::expected<Request, Error>>);
static_assert(
    std::is_same_v<decltype(RequestView::fromBytes(std::span<const uint8_t>{})),
                   std::expected<RequestView, Error>>);

template <class T>
concept CanSplit = requires { split(std::declval<T>()); };
template <class T>
concept CanTokenize = requires { tokenize(std::declval<T>()); };
template <class T>
concept CanRead = requires(const reflection::Schema& s) {
  fbrequest::get(s, std::declval<T>(), "name");
};
template <class T>
concept CanReadPath =
    requires(const Path& path) { fbrequest::get(path, std::declval<T>()); };
template <class T>
concept CanView = requires { RequestView::fromBytes(std::declval<T>()); };
template <class T>
concept CanViewDocument = requires(const reflection::Schema& schema) {
  DocumentView::fromBytes(schema, std::declval<T>());
};
template <class T>
concept CanViewBound =
    requires { BoundRequestView::fromBytes(std::declval<T>()); };
template <class T>
concept CanReplay = requires { readBound(std::declval<T>(), "schema"); };
template <class T>
concept CanBorrowText = requires { std::declval<T>().text(); };
template <class T>
concept CanBorrowOffsets = requires { std::declval<T>().offsets(); };

template <class T>
concept CanBorrowSchema = requires { std::declval<T>().schema(); };
template <class T>
concept CanBorrowRequest = requires { std::declval<T>().view(); };
template <class T>
concept CanBorrowBytes = requires { std::declval<T>().bytes(); };
template <class T>
concept CanBorrowWire = requires { std::declval<T>().serialized(); };

template <class T, bool allowed>
constexpr bool requestBorrows =
    CanBorrowRequest<T> == allowed && CanBorrowBytes<T> == allowed
    && CanBorrowWire<T> == allowed;
static_assert(requestBorrows<Request&, true>
              && requestBorrows<const Request&, true>);
static_assert(requestBorrows<Request, false>
              && requestBorrows<const Request, false>);
static_assert(CanBorrowSchema<SchemaBuffer&>
              && CanBorrowSchema<const SchemaBuffer&>);
static_assert(!CanBorrowSchema<SchemaBuffer>
              && !CanBorrowSchema<const SchemaBuffer>);

template <class T, bool allowed>
constexpr bool text = CanSplit<T> == allowed && CanTokenize<T> == allowed;
template <class T, bool allowed>
constexpr bool bytes = CanRead<T> == allowed && CanReadPath<T> == allowed
                       && CanViewDocument<T> == allowed && CanView<T> == allowed
                       && CanReplay<T> == allowed && CanViewBound<T> == allowed;
static_assert(text<std::string, false> && text<const std::string, false>);
static_assert(text<std::string&, true> && text<const std::string&, true>);
static_assert(text<std::string_view, true> && text<decltype("delete x"), true>);
static_assert(bytes<ByteBuffer, false> && bytes<const ByteBuffer, false>);
static_assert(bytes<std::array<uint8_t, 8>, false>);
static_assert(bytes<ByteBuffer&, true> && bytes<const ByteBuffer&, true>);
static_assert(bytes<std::span<const uint8_t>, true>
              && bytes<std::span<uint8_t>, true>);
static_assert(CanBorrowText<const Path&> && !CanBorrowText<Path>);
static_assert(CanBorrowOffsets<Path&> && !CanBorrowOffsets<const Path>);
static_assert(requires(const Path& path) {
  exists(path, ByteBuffer{});
  Request::fromBytes(ByteBuffer{});
});
}  // namespace
