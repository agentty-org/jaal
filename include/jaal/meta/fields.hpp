#pragma once
#include <jaal/meta/target.hpp>
// jaal::meta::fields — the field types of a plain struct, at compile time.
//
// The one piece of "reflection" jaal needs. C++26 structured binding packs
// (P1061) let a template bind every field of an aggregate:
//
//     auto& [...xs] = t;
//
// and __builtin_structured_binding_size(T) (GCC 16, clang 22) says softly
// whether T can be bound at all. That matters: binding a union, a type with
// private fields, or a type with fields in both itself and a base is a hard
// error inside a function body, which no concept can catch. The builtin
// turns those into a clean `false`.
//
// Field types are reported exactly as a CONST binding sees them:
//   - a normal field `int x`         → const int
//   - a `mutable` field              → int          (non-const: used by Frozen)
//   - a reference field `int& r`     → int&         (references keep their kind)
//   - an array field `int a[3]`      → const int[3]
//
// When structured binding packs aren't available (MSVC today), `aggregate_struct`
// is false for everything and callers fall back to shallow rules.

#include <cstddef>
#include <type_traits>
#include <utility>

#include "list.hpp"
#include "algo.hpp"

namespace jaal::meta {

#if defined(__cpp_structured_bindings) && __cpp_structured_bindings >= 202411L \
    && defined(__has_builtin)
#  if __has_builtin(__builtin_structured_binding_size)
#    define JAAL_HAS_FIELDS 1
#  endif
#endif
#ifndef JAAL_HAS_FIELDS
#  define JAAL_HAS_FIELDS 0
#endif

// Without this, every struct looks opaque, so jaal's Sendable and Frozen
// checks reject EVERY program with "a class jaal can't see inside" pointing
// at the user's first message type. That diagnoses the wrong thing: the
// program is fine, the language level isn't. Say so directly. MSVC and
// Android are the exceptions on shallow rules: Termux and the NDK ship clang
// 21, one release short of P1061, and the same sources are proven deeply by
// the GCC and clang CI legs. Everything else needs C++26.
#if !JAAL_HAS_FIELDS && !JAAL_CC_MSVC_ABI && !JAAL_OS_ANDROID
#  error "jaal needs C++26 structured binding packs (P1061) to check messages are Sendable: build with -std=c++26 (or -std=c++2c) on GCC 16+ or clang 22+."
#endif

inline constexpr bool has_fields_support = JAAL_HAS_FIELDS;

// ── aggregate_struct ─────────────────────────────────────────────────────
// A class whose fields can ALL be bound: every non-static data member is
// public and declared in one class. That includes aggregates, and also value
// types with constructors (Vec2{x, y}) -- their fields are still the whole of
// their state, so jaal can prove them instead of a human claiming it. A class
// with any private field can't be bound and still needs an opt-in, as can a
// polymorphic one (a base can't see what a derived class adds).
// A class with a tuple protocol (std::tuple_size<T>) is NOT one: a binding
// then yields the elements its get<I>() declares, not its data members, so
// it can hide any state. std::pair, std::tuple and std::array have their own
// rules in core/stdshape.hpp; any other such class needs an opt-in.

namespace detail {
/// T specialises std::tuple_size, so a structured binding uses get<I>().
template <class T>
concept has_tuple_protocol = requires { std::tuple_size<T>::value; };

/// A class a structured binding can take apart: by its fields, or by its
/// tuple protocol. Only for walks that may trust what get<I>() declares
/// (core/diff.hpp, and JoinFree, which is opt-out); safety checks use
/// aggregate_struct.
template <class T>
concept destructurable =
    has_fields_support
    && std::is_class_v<T>
    && !std::is_polymorphic_v<T>
    && !std::is_union_v<T>
#if JAAL_HAS_FIELDS
    && requires { __builtin_structured_binding_size(T); }
#endif
    ;
}  // namespace detail

template <class T>
concept aggregate_struct = detail::destructurable<T> && !detail::has_tuple_protocol<T>;

// ── fields_t ─────────────────────────────────────────────────────────────────────
// The pack binding below is SYNTAX that older compilers can't even parse,
// so the whole definition is compiled out without support. aggregate_struct
// is then false for every type, and fields_t is never instantiated.
#if JAAL_HAS_FIELDS
namespace detail {
template <class T>
auto bind_fields(const T& t) {
    auto& [... xs] = t;
    return list<decltype(xs)...>{};
}
template <class T>
auto bind_declared(T& t) {
    auto& [... xs] = t;
    return list<decltype(xs)...>{};
}
}  // namespace detail

template <aggregate_struct T>
using fields_t = decltype(detail::bind_fields(std::declval<const T&>()));

// The field types as DECLARED: a non-const binding, so `const int x` is
// `const int` and `int x` is `int`. Sync uses it to tell a field nobody can
// write from one anybody can.
template <aggregate_struct T>
using declared_fields_t = decltype(detail::bind_declared(std::declval<T&>()));
#else
template <aggregate_struct T>
using fields_t = list<>;   // unreachable: aggregate_struct is always false
template <aggregate_struct T>
using declared_fields_t = list<>;
#endif

// The binding types as a const binding sees them, with the top-level const
// removed. A `mutable` field still differs: it was never const to begin with.
// Use fields_t when you need to tell them apart (Frozen does).
template <aggregate_struct T>
using field_types_t = transform_t<std::remove_const_t, fields_t<T>>;

}  // namespace jaal::meta
