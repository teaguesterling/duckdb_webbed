#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/enums/file_compression_type.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include <type_traits>
#include <utility>

// Detect new DuckDB API (post v1.4) by checking for moved headers.
// When ListVector/StructVector moved to duckdb/common/vector/, the bind
// function signature and field accessors changed in the same DuckDB version.
#if __has_include("duckdb/common/vector/list_vector.hpp")
#define DUCKDB_HAS_NEW_VECTOR_HEADERS 1
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#endif

#if __has_include("duckdb/function/scalar_function.hpp")
#include "duckdb/function/scalar_function.hpp"
#endif

#if __has_include("duckdb/function/function_set.hpp")
#include "duckdb/function/function_set.hpp"
#endif

// duckdb::Identifier is a name type that, on DuckDB main, replaced std::string as the key of
// child_list_t (STRUCT/UNION field names), as the element of table-function bind name vectors,
// and as several name-typed fields (table alias, Expression::GetAlias). It does not implicitly
// convert to/from std::string, so every read and construction at those boundaries goes through a
// helper below.
//
// DO NOT use this macro to decide WHICH name type a boundary uses. The header's existence is a
// PROXY for the change, not the change itself, and the two have already come apart upstream:
//
//   v1.5-variegata @ b155d6f63c (our pin)  no identifier.hpp   bind/keys/alias: string
//   v1.5-variegata @ tip f3be2750f5        HAS identifier.hpp  bind/keys/alias: STILL string
//   main (v2.0)                            HAS identifier.hpp  bind/keys/alias: Identifier
//
// identifier.hpp was backported to the stable branch WITHOUT the signature changes. Anything
// keyed on __has_include therefore flips to Identifier on a DuckDB that still wants string, and
// the whole extension stops compiling on the next submodule bump. Each boundary below instead
// asks DuckDB what type its OWN container holds, which cannot drift because it IS the thing
// that changes.
//
// This macro's only remaining job is to gate whether an Identifier overload can EXIST.
#if __has_include("duckdb/common/identifier.hpp")
#define DUCKDB_HAS_IDENTIFIER 1
#include "duckdb/common/identifier.hpp"
#endif

#if __has_include("duckdb/function/table_function.hpp")
#include "duckdb/function/table_function.hpp"
#endif
#if __has_include("duckdb/parser/tableref.hpp")
#include "duckdb/parser/tableref.hpp"
#endif
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
// DuckDB main only: declares Context::GetRegisteredState (see GetRegisteredState below).
#if __has_include("duckdb/main/context.hpp")
#include "duckdb/main/context.hpp"
#endif

namespace duckdb {

// --- name types, each derived from the container that actually holds it ---
// These are three INDEPENDENT boundaries. They happen to move together on main and to be string
// on both v1.5 refs, but they are separate declarations upstream and are probed separately here,
// for the same reason the macro above must not decide any of them.

//! child_list_t key: STRUCT/UNION field names.
using CompatFieldName = typename child_list_t<int>::value_type::first_type;

//! Element of the `names` out-parameter of a table-function bind callback. Spell that parameter
//! vector<CompatName> in every bind DECLARATION and DEFINITION.
using CompatName = typename std::remove_reference<decltype(
    std::declval<TableFunctionBindInput &>().input_table_names)>::type::value_type;

//! Type of TableRef::alias, set by a bind_replace callback.
using CompatAliasName = decltype(TableRef::alias);

// --- Identifier <-> string boundary helpers ---
// CompatIdentifierName: read the raw string name back out of any of the above.
// CompatMakeIdentifier / CompatMakeName / CompatMakeAlias: build one from a runtime string.
//
// Only the READ side needs the macro, and only so an Identifier overload can exist at all. The
// string overload is always present: on a DuckDB that has Identifier but still types these
// boundaries as string, BOTH overloads are needed and they are unambiguous because the argument
// types are distinct.
#ifdef DUCKDB_HAS_IDENTIFIER
inline const string &CompatIdentifierName(const Identifier &id) {
	return id.GetIdentifierName();
}
#endif
inline const string &CompatIdentifierName(const string &name) {
	return name;
}

// The WRITE side needs no macro at all: each helper names its own boundary's type, so it yields
// a string or an Identifier according to what that boundary actually holds. Both spellings work
// as a constructor call -- Identifier(string) is the explicit ctor, string(string) is the copy.
inline CompatFieldName CompatMakeIdentifier(string name) {
	return CompatFieldName(std::move(name));
}
inline CompatName CompatMakeName(string name) {
	return CompatName(std::move(name));
}
inline CompatAliasName CompatMakeAlias(string name) {
	return CompatAliasName(std::move(name));
}

// Only the bind SIGNATURES move. Identifier's constructor from `const char *` is IMPLICIT (a
// literal is an identifier by intent) while its constructor from `string` is EXPLICIT (promoting
// a runtime string is a deliberate act), so `names.push_back("filename")` compiles unchanged and
// only the places a *runtime* string crosses the boundary need CompatMakeName. Deliberately NOT
// an implicit conversion -- the explicitness is the point of the upstream change.

// Bulk form of CompatIdentifierName, for the places a bind function copies its whole `names`
// vector into a plain vector<string> held in bind data. `assign`/`=` no longer compiles once
// CompatName is Identifier, so the copy is element-wise.
inline vector<string> CompatNamesToStrings(const vector<CompatName> &names) {
	vector<string> result;
	result.reserve(names.size());
	for (auto &name : names) {
		result.push_back(CompatIdentifierName(name));
	}
	return result;
}

// --- LogicalType alias ---
// v1.5: void SetAlias(string)                -- mutates in place
// v2.0: LogicalType WithAlias(string) const  -- returns a copy, so a type whose type-info is
//       shared is never mutated behind another holder's back. SetAlias is REMOVED, not
//       deprecated.
//
// Probed for the MEMBER rather than keyed off DUCKDB_HAS_IDENTIFIER: these are independent
// upstream changes, and tying one to the other would silently pick the wrong branch if they ever
// land in different releases.
//
// TAG DISPATCH, NOT `if constexpr`. This extension compiles at C++11 on Linux ON PURPOSE (see the
// comment on the MSVC-only /std:c++17 block in CMakeLists.txt: forcing C++17 here makes
// static-const data members in duckdb's headers acquire implicit inline linkage in our TUs but
// not in libduckdb's C++11-built ones, which is a multiple-definition link error). Two overloaded
// function TEMPLATES give the same "only the taken branch is instantiated" property without it.
template <class T, class = void>
struct CompatHasWithAlias : std::false_type {};
template <class T>
struct CompatHasWithAlias<T, decltype(void(std::declval<const T &>().WithAlias(string())))> : std::true_type {};

template <class TYPE>
inline LogicalType CompatWithAliasImpl(TYPE type, string alias, std::true_type) {
	return type.WithAlias(std::move(alias)); // v2.0: returns a copy
}
template <class TYPE>
inline LogicalType CompatWithAliasImpl(TYPE type, string alias, std::false_type) {
	type.SetAlias(std::move(alias)); // v1.5: mutates in place
	return type;
}

template <class TYPE>
inline LogicalType CompatWithAlias(TYPE type, string alias) {
	return CompatWithAliasImpl(std::move(type), std::move(alias), CompatHasWithAlias<TYPE>());
}

// --- Timestamp finite check ---
//
// v1.5: static bool Timestamp::IsFinite(timestamp_t)
// v2.0: bool timestamp_t::IsFinite() const  -- the check moved onto the value type, matching
//       date_t::IsFinite(). The static is REMOVED, not deprecated, so the v1.5 spelling is a
//       hard compile error on v2.0 and the v2.0 spelling is one on v1.5.
//
// NO VERSION PROBE HERE, UNLIKE THE SHIMS ABOVE. timestamp_t::infinity() and ::ninfinity() are
// public on BOTH lines, and the comparison below is exactly the body of v1.5's static (see
// timestamp.hpp:181 at v1.5.6), so one portable spelling covers both without tag dispatch.
// Verified by compiling all three spellings against v1.5.6 (C++11 and C++17) and the v2.0
// pin: only this one is OK in all three.
inline bool CompatIsFinite(timestamp_t ts) {
	return ts != timestamp_t::infinity() && ts != timestamp_t::ninfinity();
}

// --- Running a BoundCastInfo ---
//
// v1.5: public members function, init_local_state and cast_data.
// v2.0: the members are private, behind Cast(), HasInitLocalState() and GetCastData().
//
// Probed for GetCastData(), with the tag dispatch above. The v1.5 overload names the members
// through a template parameter, so on v2.0 it is never instantiated.
template <class T, class = void>
struct CompatHasGetCastData : std::false_type {};
template <class T>
struct CompatHasGetCastData<T, decltype(void(std::declval<const T &>().GetCastData()))> : std::true_type {};

template <class CAST>
inline unique_ptr<FunctionLocalState> CompatInitCastLocalStateImpl(const CAST &cast, std::true_type) {
	if (!cast.HasInitLocalState()) {
		return nullptr;
	}
	CastLocalStateParameters local_parameters(nullptr, cast.GetCastData());
	return cast.InitLocalState(local_parameters);
}
template <class CAST>
inline unique_ptr<FunctionLocalState> CompatInitCastLocalStateImpl(const CAST &cast, std::false_type) {
	if (!cast.init_local_state) {
		return nullptr;
	}
	CastLocalStateParameters local_parameters(nullptr, cast.cast_data.get());
	return cast.init_local_state(local_parameters);
}

template <class CAST>
inline bool CompatRunCastImpl(const CAST &cast, Vector &source, Vector &result, idx_t count, string *error,
                              optional_ptr<FunctionLocalState> local_state, std::true_type) {
	CastParameters parameters(cast.GetCastData(), false, error, local_state);
	return cast.Cast(source, result, count, parameters);
}
template <class CAST>
inline bool CompatRunCastImpl(const CAST &cast, Vector &source, Vector &result, idx_t count, string *error,
                              optional_ptr<FunctionLocalState> local_state, std::false_type) {
	CastParameters parameters(cast.cast_data.get(), false, error, local_state);
	return cast.function(source, result, count, parameters);
}

// The cast's local state, or null when it has none. It is made with no client context. ICU's VARCHAR to
// TIMESTAMPTZ cast on v2.0 keeps its calendar there and needs only the cast data.
inline unique_ptr<FunctionLocalState> CompatInitCastLocalState(const BoundCastInfo &cast) {
	return CompatInitCastLocalStateImpl(cast, CompatHasGetCastData<BoundCastInfo>());
}

// Run a cast with errors written to *error instead of thrown. False when the cast reports a failure.
inline bool CompatRunCast(const BoundCastInfo &cast, Vector &source, Vector &result, idx_t count, string *error,
                          optional_ptr<FunctionLocalState> local_state) {
	return CompatRunCastImpl(cast, source, result, count, error, local_state, CompatHasGetCastData<BoundCastInfo>());
}

// --- FileCompressionType from a parameter string ---
//
// v1.5: enum class, parsed by the free function FileCompressionTypeFromString(const string &),
//       which throws on an unknown name.
// v2.0: a class wrapping the scheme's name (so extensions can register their own), built by an
//       implicit FileCompressionType(string) constructor that normalizes the same aliases.
//       FileCompressionTypeFromString is REMOVED.
//
// Probed by the constructor, the thing that changed. The v1.5 call takes a template-dependent
// argument so its unqualified lookup is deferred to instantiation: on v2.0 the name does not
// exist and that overload is never instantiated.
template <class STR>
inline FileCompressionType CompatFileCompressionTypeImpl(const STR &input, std::true_type) {
	return FileCompressionType(input);
}
template <class STR>
inline FileCompressionType CompatFileCompressionTypeImpl(const STR &input, std::false_type) {
	return FileCompressionTypeFromString(input);
}
inline FileCompressionType CompatFileCompressionTypeFromString(const string &input) {
	return CompatFileCompressionTypeImpl(input, std::is_constructible<FileCompressionType, string>());
}

#ifdef DUCKDB_HAS_NEW_VECTOR_HEADERS

// --- Bind function signature ---
#define DUCKDB_SCALAR_BIND_PARAMS  BindScalarFunctionInput &bind_input
#define DUCKDB_SCALAR_BIND_CONTEXT bind_input.GetClientContext()
#define DUCKDB_SCALAR_BIND_ARGS    bind_input.GetArguments()

// --- ScalarFunction property setters (fields are now private) ---
inline void SetScalarFunctionNullHandling(ScalarFunction &func, FunctionNullHandling handling) {
	func.SetNullHandling(handling);
}
// v2.0-cyanoptera removed the ScalarFunction::SetVarArgs setter; varargs is a
// signature parameter now. The constructor sets it internally via
// AddArgs("args") + AddKwargs("kwargs") (function.cpp SimpleFunction ctor), and
// GetSignature() is mutable post-construction, so do the same here — keeps the
// existing call sites (including lambdas that receive an already-built function)
// working without a construction rewrite.
// GATED BY DETECTION, NOT BY DUCKDB_HAS_NEW_VECTOR_HEADERS. That sentinel is true on
// BOTH post-1.5 lines (list_vector.hpp: 404 on v1.5.6, 200 on duckdb main AND on
// v2.0-cyanoptera), but the lines diverged BOTH WAYS here. Measured on
// src/include/duckdb/function/function.hpp (2026-09-30):
//
//   ref                AddArgs / AddKwargs   SetVarArgs
//   duckdb main              0 / 0               4
//   v2.0-cyanoptera          1 / 1               0
//
// So an #ifdef on the vector-headers sentinel compiles the cyanoptera call against
// duckdb main, where neither AddArgs nor AddKwargs exists and the SetVarArgs it
// replaced is still there -- turning duckdb-main-canary red. That job is if:-gated to
// workflow_dispatch / push-on-main, so it reports SKIPPED on a PR and would only break
// AFTER the merge landed. (WEBBED_HAS_TYPED_KWARGS would also discriminate correctly,
// since AddArgs/AddKwargs arrived with the same signature refactor; detecting the
// member directly needs no second sentinel to keep in sync with the first.)
//
// BOTH overloads MUST be templates. Tag dispatch only picks which one is CALLED; a
// non-template `inline` function is type-checked whether or not it is called, so with
// plain overloads the duckdb-main body is still compiled against cyanoptera and fails
// there -- CI caught exactly that on #172, where the error named the std::true_type
// overload, the branch cyanoptera does NOT take. Same C++11 tag-dispatch idiom as
// CompatWithAlias above (this TU is C++11 on purpose; see that comment).
template <class T, class = void>
struct CompatHasSetVarArgs : std::false_type {};
template <class T>
struct CompatHasSetVarArgs<T, decltype(void(std::declval<T &>().SetVarArgs(std::declval<LogicalType>())))>
    : std::true_type {};

template <class FUNC>
inline void SetScalarFunctionVarArgsImpl(FUNC &func, LogicalType varargs, std::true_type) {
	// duckdb main: the setter survives, forwarding to FunctionSignature::SetVarArgs.
	func.SetVarArgs(std::move(varargs));
}
template <class FUNC>
inline void SetScalarFunctionVarArgsImpl(FUNC &func, LogicalType varargs, std::false_type) {
	// v2.0-cyanoptera: mirror what the SimpleFunction ctor does internally. Split into two
	// statements rather than chaining: pre-C++17 the move in a chained `.AddArgs(varargs).AddKwargs(
	// std::move(varargs))` is not guaranteed sequenced after AddArgs runs, so AddArgs could read a
	// moved-from LogicalType and silently take the wrong type. This TU targets C++11.
	auto &signature = func.GetSignature();
	signature.AddArgs("args", varargs);
	signature.AddKwargs("kwargs", std::move(varargs));
}
inline void SetScalarFunctionVarArgs(ScalarFunction &func, LogicalType varargs) {
	SetScalarFunctionVarArgsImpl(func, std::move(varargs), CompatHasSetVarArgs<ScalarFunction>());
}

// --- Per-connection registered state (#311) ---
// duckdb/duckdb#28314 (merged 2026-11-04, 5632eb73) moved ClientContext::registered_state into
// the new Context class; #28417 then renamed the accessor to ClientContext::GetContext(). On
// DuckDB main the manager is context.GetContext().GetRegisteredState(); v2.0.1 and
// v2.0-cyanoptera still have the public member. Probed on the member itself, the thing that
// moved. Both overloads are templates for the reason given at CompatHasSetVarArgs above.
template <class T, class = void>
struct CompatHasRegisteredStateMember : std::false_type {};
template <class T>
struct CompatHasRegisteredStateMember<T, decltype(void(std::declval<T &>().registered_state))> : std::true_type {};

template <class CTX>
inline RegisteredStateManager &GetRegisteredStateImpl(CTX &context, std::true_type) {
	return *context.registered_state;
}
template <class CTX>
inline RegisteredStateManager &GetRegisteredStateImpl(CTX &context, std::false_type) {
	return context.GetContext().GetRegisteredState();
}
inline RegisteredStateManager &GetRegisteredState(ClientContext &context) {
	return GetRegisteredStateImpl(context, CompatHasRegisteredStateMember<ClientContext>());
}

// --- Vector helpers ---
// ListVector::GetEntry deprecated in favor of GetChild
inline Vector &CompatListGetChild(Vector &v) {
	return ListVector::GetChildMutable(v);
}
// ToUnifiedFormat lost the count parameter
inline void CompatToUnifiedFormat(Vector &v, idx_t /*count*/, UnifiedVectorFormat &data) {
	v.ToUnifiedFormat(data);
}
// StructVector::GetEntries returns vector<Vector>& (not vector<unique_ptr<Vector>>&)
inline Vector &CompatStructGetField(Vector &v, idx_t field_idx) {
	return StructVector::GetEntries(v)[field_idx];
}

// --- Output chunk finalization ---
// DuckDB main requires vector buffers to have their size set after SetValue writes.
// SetChildCardinality sets both chunk count and FlatVector::SetSize on each column.
inline void CompatSetOutputCardinality(DataChunk &chunk, idx_t count) {
	chunk.SetChildCardinality(count);
}

// --- Constant folding workaround ---
// DuckDB main's VectorStructBuffer::SetVectorType throws InternalException when
// the optimizer constant-folds functions returning STRUCT-containing types
// (LIST(STRUCT), STRUCT, MAP). Mark them VOLATILE to skip constant folding.
//
// There is deliberately NO FunctionSet overload. DuckDB v2.0's FunctionSet<T>::functions yields
// shared_ptr<const T>, so a set cannot hand out a mutable member to configure after the fact:
//
//   error: 'class duckdb::shared_ptr<const duckdb::ScalarFunction>' has no member
//          named 'SetStability'
//
// Shimming that would be wrong rather than merely awkward -- the supported shape is to finish
// configuring each ScalarFunction BEFORE it goes into the set. Call this on the function, then
// AddFunction it.
inline void PreventStructConstantFolding(ScalarFunction &func) {
	func.SetStability(FunctionStability::VOLATILE);
}

// --- Type promotion ---
// ForceMaxLogicalType(left, right) now requires a ClientContext (to consult extension-registered
// casts). DefaultForceMaxLogicalType is the context-free variant using only built-in CastRules,
// which matches the semantics of the old 2-argument overload.
inline LogicalType CompatForceMaxLogicalType(const LogicalType &left, const LogicalType &right) {
	return LogicalType::DefaultForceMaxLogicalType(left, right);
}

#else // Old API

#define DUCKDB_SCALAR_BIND_PARAMS                                                                                      \
	ClientContext &context, ScalarFunction &bound_function, vector<unique_ptr<Expression>> &arguments
#define DUCKDB_SCALAR_BIND_CONTEXT context
#define DUCKDB_SCALAR_BIND_ARGS    arguments

inline void SetScalarFunctionNullHandling(ScalarFunction &func, FunctionNullHandling handling) {
	func.null_handling = handling;
}
// v1.5: varargs is a public member; set it directly.
inline void SetScalarFunctionVarArgs(ScalarFunction &func, LogicalType varargs) {
	func.varargs = std::move(varargs);
}

inline Vector &CompatListGetChild(Vector &v) {
	return ListVector::GetEntry(v);
}
inline void CompatToUnifiedFormat(Vector &v, idx_t count, UnifiedVectorFormat &data) {
	v.ToUnifiedFormat(count, data);
}
inline Vector &CompatStructGetField(Vector &v, idx_t field_idx) {
	return *StructVector::GetEntries(v)[field_idx];
}

inline void CompatSetOutputCardinality(DataChunk &chunk, idx_t count) {
	chunk.SetCardinality(count);
}

// No-op on old API — constant folding works fine for complex types
inline void PreventStructConstantFolding(ScalarFunction &) {
}

inline LogicalType CompatForceMaxLogicalType(const LogicalType &left, const LogicalType &right) {
	return LogicalType::ForceMaxLogicalType(left, right);
}

#endif

// Add a function to a function set with the VOLATILE marking applied to the function FIRST.
// This is the only order that works on DuckDB v2.0, where FunctionSet<T>::functions yields
// shared_ptr<const T> and a set member can no longer be configured after it has been added.
// Defined outside the #ifdef because it delegates to whichever PreventStructConstantFolding
// overload the branch above selected (a no-op on the old API).
// DuckDB v2.0 enforces a scalar function's declared error mode at runtime: a
// function that throws without having called SetFallible() surfaces as
//   INTERNAL Error: Scalar function "x" threw an execution error, but the
//   function is not marked as fallible
// rather than as the error it threw. Applied at CONSTRUCTION, wrapping the
// ScalarFunction expression, so it is set before the function is added to a
// set -- on v2.0 a set member is shared_ptr<const T> and cannot be configured
// after AddFunction. SetFallible() exists on the pinned 1.5 too, where it only
// informs the optimizer, so there is nothing to guard.
inline ScalarFunction Fallible(ScalarFunction fn) {
	fn.SetFallible();
	return fn;
}

template <typename T>
inline void PreventStructConstantFoldingAndAdd(FunctionSet<T> &func_set, T func) {
	PreventStructConstantFolding(func);
	func_set.AddFunction(std::move(func));
}

// --- ConstantExpression from a Value ---------------------------------------
// v2.0 deletes ConstantExpression(const Value &) ("Values are not literals -- use
// ConstantExpression::FromValue"); v1.5 has the constructor and no FromValue.
// Probe FromValue, the thing that changed. From duckdb_markdown c86abc0.
template <class T, class = void>
struct CompatHasFromValue : std::false_type {};
template <class T>
struct CompatHasFromValue<T, decltype(void(T::FromValue(std::declval<const Value &>())))> : std::true_type {};

template <class CE>
inline unique_ptr<ParsedExpression> CompatConstantImpl(Value value, std::true_type) {
	return CE::FromValue(value);
}
template <class CE>
inline unique_ptr<ParsedExpression> CompatConstantImpl(Value value, std::false_type) {
	return make_uniq<CE>(std::move(value));
}
//! A parsed expression for a literal value, on either DuckDB line.
template <class CE = ConstantExpression>
inline unique_ptr<ParsedExpression> CompatConstant(Value value) {
	return CompatConstantImpl<CE>(std::move(value), CompatHasFromValue<CE>());
}

// --- writable flat vector data and validity --------------------------------
// v2.0 makes FlatVector::GetData and Validity const and adds GetDataMutable and ValidityMutable;
// v1.5 returns mutable data from GetData and Validity. Probe GetDataMutable, the thing that changed.
template <class FV, class = void>
struct CompatHasGetDataMutable : std::false_type {};
template <class FV>
struct CompatHasGetDataMutable<FV, decltype(void(FV::GetDataMutable(std::declval<Vector &>())))> : std::true_type {};

template <class T, class FV>
inline T *CompatFlatDataImpl(Vector &vector, std::true_type) {
	return FV::template GetDataMutable<T>(vector);
}
template <class T, class FV>
inline T *CompatFlatDataImpl(Vector &vector, std::false_type) {
	return FV::template GetData<T>(vector);
}
template <class FV>
inline ValidityMask &CompatFlatValidityImpl(Vector &vector, std::true_type) {
	return FV::ValidityMutable(vector);
}
template <class FV>
inline ValidityMask &CompatFlatValidityImpl(Vector &vector, std::false_type) {
	return FV::Validity(vector);
}
//! A flat vector's data, writable, on either DuckDB line.
template <class T, class FV = FlatVector>
inline T *CompatFlatData(Vector &vector) {
	return CompatFlatDataImpl<T, FV>(vector, CompatHasGetDataMutable<FV>());
}
//! A flat vector's validity mask, writable, on either DuckDB line.
template <class FV = FlatVector>
inline ValidityMask &CompatFlatValidity(Vector &vector) {
	return CompatFlatValidityImpl<FV>(vector, CompatHasGetDataMutable<FV>());
}

namespace compat_detail {
struct HasFromValueProbe {
	explicit HasFromValueProbe(const Value &) = delete;
	static unique_ptr<ParsedExpression> FromValue(const Value &);
};
struct NoFromValueProbe {
	explicit NoFromValueProbe(Value);
};
static_assert(CompatHasFromValue<HasFromValueProbe>::value, "CompatHasFromValue must detect FromValue (v2.0 shape)");
static_assert(!CompatHasFromValue<NoFromValueProbe>::value,
              "CompatHasFromValue must not fire without FromValue (v1.5 shape)");
} // namespace compat_detail

} // namespace duckdb
