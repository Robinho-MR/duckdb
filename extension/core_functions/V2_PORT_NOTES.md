# Porting core_functions to the stable V2 C API: status (WIP)

Goal: build `core_functions` against the stable C++ API only (`tools/cpp/duckdb_cpp.hpp`, as `extension/icu` already
is), so it includes nothing of the engine.

This change moves every function that **cannot** be ported with the API into core (`src/function/...`). The functions
left in `extension/core_functions` can be ported with the API of the integration branch `core-functions-v2-deps`. The
port itself is a follow-up, one directory at a time.

Audit: 299 `functions.json` entries. The first pass (API as of main `bef405e32c2`) moved 99 into core. 91 of them are
back in the extension, unblocked by the component PRs below, so **8 stay in core**: 6 blocked by missing API calls
and 2 by structural issues. 291 are in the extension.

list_transform, list_filter and list_reduce (with their aliases) are the first functions back as stable C++ API code
rather than main's engine code: `scalar/list/list_lambdas.cpp`, registered by `core_functions_v2.cpp`, which the
extension's `Load` runs as a statically linked V2 extension of the same name. They and the files they are built from
include nothing of the engine. list_aggregate (with its aliases) follows in `scalar/list/list_aggregate.cpp`: the
engine binds the catalog aggregate the call names and runs it over the lists of each chunk. list_distinct and
list_unique (with their aliases) are in `scalar/list/list_distinct.cpp`, and `^@` (with its alias starts_with) in
`scalar/string/starts_with.cpp`. histogram_exact is the first aggregate back as stable C++ API code, in
`aggregate/nested/histogram_exact.cpp`, which also has the binned `histogram(x, bins)`. mode and entropy
(`aggregate/holistic/mode.cpp`) and `histogram(x)` (`aggregate/nested/histogram.cpp`) count their values in
`core_functions_v2_counts.hpp`, on the keys of `core_functions_v2_keys.hpp` that histogram_exact uses.

## API this port builds on

`core-functions-v2-deps` = main + these fork PRs. Each is generic (several extensions use it) and tested in C and C++.

| PR | API | Functions it brought back |
| --- | --- | --- |
| Robinho-MR/duckdb#492 (with #499) | Aggregate state types: `VALUE` / `OPTIONAL_VALUE` / `CUSTOM` layouts with export/import, so `EXPORT_STATE`, `finalize`, `combine`, `combine_aggr`, perfect hash aggregation and grouping-set combining work | corr, covar_pop, covar_samp, favg, sem, stddev_pop, stddev_samp, var_pop, var_samp, regr_avgx, regr_avgy, regr_count, regr_intercept, regr_r2, regr_slope, regr_sxx, regr_sxy, regr_syy, bool_and, bool_or, kahan_sum, kurtosis, kurtosis_pop, product, skewness |
| Robinho-MR/duckdb#529 | State arena: `aggregate_function_{update,combine}_get_arena` (C++ `UpdateInput/CombineInput::GetArena`). Variable-size state data without a destroy callback | bit_and, bit_or, bit_xor (BIT overloads) |
| commit on `core-functions-v2-deps` | `aggregate_function_import_get_arena` (needs #492 and #529; joins whichever lands second) | imported BIT states |
| Robinho-MR/duckdb#530 | `context_get_transaction_start_time` (C++ `Context::GetTransactionStartTime`) | get_current_timestamp, age |
| Robinho-MR/duckdb#531 | `context_random_next_seed` / `context_random_set_seed` (C++ `Context::NextRandomSeed` / `SetRandomSeed`): the client's engine that `random()` and `SAMPLE` use | random, setseed, uuid, uuidv4, uuidv7 |
| Robinho-MR/duckdb#540 | `FUNCTION_PROPERTY_AGG_HOLISTIC` (C++ `SetHolistic`): no segment trees for framed windows, holistic in grouping sets | with #541: median, mad, quantile_cont, quantile_disc |
| Robinho-MR/duckdb#541 | Window callbacks (`aggregate_function_set_window{,_init}_callback`, C++ `SetWindowCallback` / `SetWindowInitCallback`): the partition, its frames, shared and local states, as core's `window_init` / `window_batch` | with #540: median, mad, quantile_cont, quantile_disc |
| Robinho-MR/duckdb#542 (on #492) | No API: `ANY` parameters resolve to the argument type at bind, so exported states record `f(T)` | quantile_disc, median (any orderable type) |
| Robinho-MR/duckdb#544 | No C API: C++ `SortKeyEncoder` / `SortKeyDecoder` / `SortKey` (the engine's sort-key bytes, as `create_sort_key`) and `VectorHash` (the engine's vector hash, as `hash()`), composed from vector reads and writes. VARIANT is not supported | arg_min, arg_max (+ `_null`, `_nulls_last`, N variants; argmin, argmax, min_by, max_by), approx_top_k, approx_count_distinct, list (+ array_agg), least, greatest |
| Robinho-MR/duckdb#545 | `aggregate_function_stats_get_max_cardinality` and `{aggregate,scalar}_function_stats_set_bind_data` (C++ `StatsInput::GetMaxCardinality` / `SetBindData`) | bitstring_agg, stats |
| Robinho-MR/duckdb#543 (on #492) | `aggregate_function_bind_set_state_constant` (C++ `BindInput::SetStateConstant`): constant arguments carried by exported states | string_agg (+ listagg, group_concat), approx_quantile, lttb, quantile_cont, quantile_disc (+ quantile) |
| Robinho-MR/duckdb#574 | `context_get_query_text`, `context_get_transaction_id`, `context_get_default_database`, `context_get_search_path` (`SEARCH_PATH_DEFAULT` / `_SET` / `_FULL`); C++ `Context::GetQueryText` / `GetTransactionId` / `GetDefaultDatabase` / `GetSearchPath` | current_query, current_schema, current_schemas, current_database, in_search_path, txid_current |
| Robinho-MR/duckdb#575 | `scalar_function_bind_replace_with_constant` / `_replace_with_cast` (C++ `BindInput::ReplaceWithConstant` / `ReplaceWithCast`): the call folds to a constant or becomes a cast of an argument. can_cast_implicitly reads the cost through the existing `cast_get_implicit_cast_cost` | typeof, get_type, can_cast_implicitly, cast_to_type |
| Robinho-MR/duckdb#576 | No C API: C++ `Factory::CreateCommonType` over `factory_create_common_type` | (least, greatest: already back, now without a raw C call) |
| Robinho-MR/duckdb#651 | `factory_create_wildcard_type` (C++ `Factory::CreateWildcardType`): a bare DECIMAL/STRUCT/TUPLE/UNION parameter that resolves to the argument's type, as core's bare-id signatures; an integer argument resolves to DECIMAL(w,0) | with the two below: `@`/abs, ceil, floor, trunc, round, round_even (DECIMAL overloads) |
| Robinho-MR/duckdb#652 | `scalar_function_set_argument_integer_rounding` (C++ `SetArgumentIntegerRounding`): `ArgProperties::integer_rounding`, read by `monotone_preimage.cpp` | ceil, floor, trunc |
| Robinho-MR/duckdb#653 | `scalar_function_stats_replace_with_argument` (C++ `StatsInput::ReplaceWithArgument`): the stats-time `expr_ptr` rewrite | abs (dropped for inputs >= 0); isnan can fold too, through the replacement by a constant still missing |
| Robinho-MR/duckdb#484 with #492 | No new API: the C++ VARIANT reader/writer and the CUSTOM state layout. Nothing hashes or sorts VARIANT values; duplicates are checked on the VARCHAR keys | variant_group_object |
| Robinho-MR/duckdb#663 (with #661) | `aggregate_function_stats_replace_call` (C++ `StatsInput::ReplaceCall`): at stats time, the call site becomes a call of another aggregate of the same schema on the same arguments, with the same return type; the fallibility set at stats time applies to it | with the next row: sum, sum_no_overflow (what `sum` becomes when the input bounds fit an int64 accumulator), count_if (`sum`'s BOOLEAN aggregate) |
| Robinho-MR/duckdb#662 | `function_bind_get_decimal_width_limit` (C++ `FunctionBindInput::GetDecimalWidthLimit`): the widest DECIMAL a call may construct, which is not always the setting (index keys, calls rebound from a serialized plan) | with the previous row: sum (DECIMAL overloads) |
| Robinho-MR/duckdb#661 | `aggregate_function_bind_set_property` / `aggregate_function_stats_set_property` and `FUNCTION_PROPERTY_FALLIBILITY` in `scalar_function_bind_set_property` (C++ `BindInput::SetFallibility`, `StatsInput::SetFallibility`): the fallibility of a call site, from its constant arguments, its types or its input bounds | avg (infallible HUGEINT/DECIMAL calls when the input bounds fit the accumulator) |
| vector_copy, alias_of and lambda PRs (numbers pending) | Scalar functions that take a lambda: a `LAMBDA` parameter, `scalar_function_set_lambda_callback` (C++ `SetLambdaCallback`) that types the lambda's parameters, and the bound lambda as a `bound_expression` (`function_bind_get_lambda`, `scalar_function_init_get_lambda`) run by `bound_expression_executor_execute_lambda` over parameter and capture rows; `scalar_function_bind_set_lambda_return_type` casts the body. Also `vector_copy` (C++ `Vector::CopyFrom`) and `{scalar,aggregate}_function_set_alias_of` (C++ `SetAliasOf`) | list_transform (+ array_transform, list_apply, array_apply, apply), list_filter (+ array_filter, filter), list_reduce (+ array_reduce, reduce) |
| Robinho-MR/duckdb#654 | `function_bind_create_collation_key` and the `bound_expression` / `bound_expression_executor` handles (C++ `FunctionBindInput::CreateCollationKey`, `BoundExpression`, `BoundExpressionExecutor`): the key the engine sorts a type by (default_collation, NOCASE/ICU, INTERVAL normalization, nested types), run on windows of a vector without copying. A deserialized plan creates the key again under the settings in effect; V2 has no unbind hook for SQL export | list_sort, list_reverse_sort, list_grade_up. Equal elements keep their order through an explicit position tie-break for all three (core's Sort keeps it only while a list's elements fit one vector; Robinho-MR/duckdb#655) |
| bound aggregate PR (number pending) | `function_bind_create_aggregate` and `bound_expression_executor_execute_aggregate` (C++ `FunctionBindInput::CreateAggregate`, `BoundExpressionExecutor::ExecuteAggregate` / `ExecuteAggregateOverLists`): a catalog aggregate bound by name over inputs of given types and the constant arguments of the call, run over groups of rows; the engine owns the states, updates them in vectorized batches and destroys them | list_aggregate (+ array_aggregate, list_aggr, array_aggr, aggregate) |
| filter-prune bridge PR (number pending) | No new C symbol: a scalar function with a BOOLEAN return type and a stats callback also prunes filters (row groups, the whole scan) from the result statistics the callback derives, when the call cannot fail | `^@` (+ starts_with) |
| template type PR (number pending, on #651) | `factory_create_template_type` (C++ `Factory::CreateTemplateType`): a template parameter type `T`, bare or nested in LIST, ARRAY, MAP or TUPLE parameters, that the binder deduces from the arguments, promotes to their common type, and substitutes in the parameter and return types, casting the arguments before the bind callback | histogram_exact; list_distinct (+ array_distinct) takes and returns `LIST(T)` without a resolve-types callback |
| frequency expression PR (number pending) | `aggregate_function_bind_set_frequency_expression` (C++ `BindInput::SetFrequencyExpression`): the call is computed from the count of each value of its argument, by SQL over aggregates of `$value`, `$frequency` and `$order_key`. A GROUP BY or an ungrouped aggregate always lowers it to a count per value and that SQL, as core's mandatory `FrequencyAggregateRewrite` does, also with the optimizer disabled; windows, list_aggregate and exported states run the callbacks | mode, entropy, histogram |
| aggregate factory PR (number pending, `v2-aggregate-factory`) | `aggregate_function_{update,combine,finalize}_get_factory` (C++ `UpdateInput/CombineInput/FinalizeInput::GetFactory`): the factory of the function's database, to create values and casts in aggregate callbacks | mode, histogram, histogram_exact (values holding a VARIANT kept exactly in the state arena) |
| C++ API PR (number pending, `v2-cpp-arena-stl-allocator`, on #529) | No new entry: `ArenaStlAllocator` and `Arena::AllocateAligned` keep a standard container in the state arena | mode, entropy, histogram (counts without a destroy callback) |
| aggregate overload PR (number pending) | No new entry: registering an aggregate under a name that already has one adds its signature as an overload, as scalar and table functions do (a signature that is already registered is refused). Before, the second registration failed with "GetAlterInfo not implemented" | histogram (x and x, bins share the name) |
| Robinho-MR/duckdb#544 with the vector_copy PR | No new API: elements compared by value (fixed-size types, NaN = NaN, -0.0 = 0.0), by bytes (VARCHAR, BLOB), by `SortKeyEncoder` key, or for types holding a VARIANT by a key built from their values (`value_key.cpp`), gathered with `Vector::CopyFrom` | list_distinct (+ array_distinct), list_unique (+ array_unique) |

Splits: `avg.cpp` (with `favg`), `sum.cpp` (with `kahan_sum`) and `sum_helpers.hpp` are back in the extension as on
main. Files split by the first pass so that portable code stays in the extension: `math/numeric.cpp`,
`generic/system_functions.cpp` and `generic/type_functions.cpp` are whole again in the extension, as on main.
`is_histogram_other_bin` moved out of `binned_histogram.cpp` into `scalar/generic/is_histogram_other_bin.cpp`, with a
copy of the two "other bin" helpers the histogram finalize shares. `histogram_exact` and the binned `histogram` are
back in the extension on the stable C++ API, in `histogram_exact.cpp`: they differ only in how a value finds its bin.
list_distinct and list_unique no longer
use the histogram map: the port deduplicates each list itself and keeps the first occurrence of each element in list
order, where core's order follows its unordered map.

## Why the 8 functions stay in core

### Missing API calls

Each row lists the blocker that is left; a function can have several.

| Missing call / capability | Functions |
| --- | --- |
| **Schema-qualified `ReplaceCall`** (today it only resolves names in the function's own schema) and zero-copy VARCHAR<->BLOB (no heap-reference API; `regex_range_filter.cpp` inserts `encode()` automatically) | encode, decode |
| **Autoload an extension by setting name** (the value lookup itself works through `Config::TryGetOption`). Not added: `config_get_option_value` would have to autoload and report core's "unrecognized configuration parameter" error with its suggestions instead of `ERROR_INPUT_INVALID` "unknown configuration option", a change of its error contract; a separate autoload call would serve only this function | current_setting |
| **Full engine `VectorType`** (V2 collapses SEQUENCE/FSST/SHREDDED/... to OTHER) | vector_type |
| **Rewrite the call into an arbitrary expression** (`bind_expression`; `ReplaceCall` only forwards a subset of the arguments) | switch (lazy CASE) |
| **Flag the binder** (`Binder::SetExtractsEmptyMemberName`, checked by the storage manager) | union_extract |

### Structural (needs a design change, not just a new call)

- **alias**: needs the argument expression's name, the call's own alias at exec, `RequiresExpressionNames` and an
  unbind hook (`sql_export_functions.cpp`, `window_range_info.cpp`).
- **index_key**: reads storage/ART internals and calls `RegisterDBRead` on the binder.

## Caveats for the functions that stay (portable, but not free)

- **Template types, but no bind-time argument casts.** `T` parameters (the template type PR) unify like core's
  `TEMPLATE`: inference through LIST, ARRAY, MAP and TUPLE, promotion to the common type and casts the optimizer
  sees. Registration rejects what core only fails at bind: a template that occurs only in the return type, nested in
  a STRUCT, UNION or an aliased type, or a templated parameter with a default. An aggregate's templated arguments are
  cast before its bind callback (core casts after the bind), so the bind reads the substituted types. Incomplete
  `ARRAY(T, ?)` parameters (array_distance and friends) still have no V2 form: they take ANY, compute the common
  type (`Factory::CreateCommonType`) and `Vector::Cast` in exec. `set_arg_type` (a bind-time cast to a type that is
  not unification, e.g. avg(DATE) to TIMESTAMP) was dropped from duckdb/duckdb#30446: use per-type overloads where
  the set of types is closed.
- **histogram_exact** sorts the bins of a type holding a VARIANT by their value key (`value_key.cpp`), not by the
  engine's sort key, so its map lists them in another order, and VARIANT objects that differ only in their field order
  are one bin.
- **mode, entropy and histogram** are computed by two paths: GROUP BY and ungrouped aggregates lower them to a count
  per value and the declared SQL, as core does, while windows, list_aggregate and exported states run the native
  counts, one hash map per state in the state arena (no destroy callback, as core), or on the heap of a window's local
  state. A state whose counts are in another arena than the combine's is copied into the combine's arena first, as
  core does. The first value of each key holding a VARIANT is kept exactly in an arena encoding (`AppendExactValue`
  in `value_key.cpp`: raw bytes per type, ENUM through its label, GEOMETRY and GEOGRAPHY through WKB, a DECIMAL wider
  than 38 digits through its digits, a type with an alias through its cast) and built back in the finalize. mode
  breaks ties by the first value seen, and
  over a window frame by the first in the frame, as core. INTERVAL values count normalized for mode (a bare
  INTERVAL) and entropy (also nested), as stored for histogram, as core. Types holding a VARIANT are keyed by their
  value key: the native `histogram(x)` lists them in value-key order, not in SQL order. The native entropy sums over
  a hash map, so its last digits can differ from core's, whose map iterates in another order (windows and
  list_entropy only; a GROUP BY is lowered).
- **Parity loss: the binned `histogram(x, bins)` refuses a type holding a VARIANT** (a not-implemented error naming
  the type), where core bins it. A value's bin is found by ordering it against the bins, and V2 cannot order VARIANT
  values as SQL does: `SortKeyEncoder` has no VARIANT case, a collation key of a VARIANT is the value itself, there is
  no call that binds a scalar comparison, and the value key orders by type text and value text. The only route left,
  `CreateAggregate("min")` run over two-row groups for every comparison (and every bin sort, per group), was not
  taken. Recorded in `test_binned_histogram.test` (3 statements) and `variant_cast_type_null.test` (1).
- **Parity loss: mode, histogram and histogram_exact refuse two UNION cases next to a VARIANT** (a not-implemented
  error naming the function), where core keeps the value. Both come from the kept first value being encoded: V2 has
  no way to create a UNION value of a given member, neither a C function nor `Value::CreateUnion`, so a member converts
  back by `Cast` to the UNION.
  - At bind: a UNION with repeated member types inside a type holding a VARIANT, as the cast cannot tell repeated
    member types apart.
  - At update: a UNION value whose active member is a VARIANT, inside a VARIANT-keyed state, as the cast reads a
    VARIANT as the value it holds. Values of the other members are kept. Only the states see it: `list_aggregate`,
    windowed mode and histogram, and histogram_exact. Plain mode and histogram count through their frequency
    expression and keep such a value.
  - entropy keeps no values and supports both. Recorded in `frequency_aggregates_variant_exact.test` (7 statements).
  - Follow-up hook (generic, not this port): a C and C++ API call that creates a UNION value from a tag and a member,
    e.g. `Value::CreateUnion(factory, type, tag, member)`; with it both refusals go away.
- **Engine helpers have to be duplicated** (as ICU did): Date/Timestamp/Interval arithmetic, StrfTime, Hugeint and
  Decimal casts, sort keys, string utilities, `VectorOperations::Hash`, the client's PCG generator (`random()` seeds
  its own generator from `Context::NextRandomSeed`, so the values after `setseed()` only match core's if the
  generator is the same), UUIDv4/v7 formatting.
- **Aggregates with a state type** need the state layout to match core's, or old exported states (and plans that
  store them) no longer read back: `VALUE` layouts must declare the same STRUCT fields as `StructStateType`.
- **Quantiles and lttb** (back with the window, holistic, ANY and state-constant PRs): quantile_disc and median on
  non-numeric types use the sort-key fallback, which the port builds on `SortKeyEncoder` / `SortKeyDecoder`; the
  quantile tree vendors `MergeSortTree`. lttb keeps its points in an arena-backed list (#529) instead of
  `ListSegmentFunctions`. Exported states must record the same constants as core's (the quantile list, the separator,
  `n`), or old states no longer read back.
- **variant_group_object** keeps one owned value per row in its state, slower than core's list segments and not
  counted against the memory limit. Its exported state stays `LIST(STRUCT(key, VARIANT))`, as core's.
- **Sort keys and hashes** (arg_min/arg_max, approx_top_k, approx_count_distinct, list, least/greatest): the C++
  helpers make one C call per row and value, slower than the engine's vectorized `CreateSortKeyHelpers` and
  `VectorOperations::Hash`. least/greatest (still engine code) can take `*args T`, so a port of them casts at bind
  rather than in exec. list loses its list-length result statistics unless the port computes them.
- **Bind data written by a stats callback** (bitstring_agg, stats) is not serialized and is absent when statistics
  propagation does not run (e.g. with the optimizer disabled): bitstring_agg without explicit min/max then fails
  as it does in core when statistics are missing. `stats()` must render the statistics as core's `ToStruct` does
  (`duckdb_v2_stats_get_value` returns string bounds as values, `stats()` renders them as text).
- **Stats callbacks** can still produce exact min/max (date_part, year, ..., list lengths), but can't swap the
  implementation (e.g. instr loses its ASCII fast path).
- **list_distinct** returns the distinct elements in the order of their first occurrence, deterministic where
  core's order was unspecified. Results that relied on core's order change.
- **list_distinct over VARIANT** compares values through `Value::VariantToValue`, which gives object fields sorted
  by key: objects that differ only in their field order are one value, where core's sort key of the storage keeps
  them apart. `SortKeyEncoder` has no VARIANT case.
- **`^@`** proves its prefix from string bounds that may be truncated, so it compares only the stored bytes: a prefix
  longer than an exact bound prunes less than core, which knows the bound is exact.
- **Aliases** are registered as separate functions, marked with `SetAliasOf`. V2 functions default to fallible, and
  `BindInput` / `StatsInput::SetFallibility` (Robinho-MR/duckdb#661) set it per call site.
- **sum**: a V2 port replaces the call site with `sum_no_overflow` from its statistics callback, which core does with
  `ReplaceImplementation` in place. Core's `sum_no_overflow` serializes whether it was installed without a statistics
  proof, and rebinds within the width limit of the stored return type; V2 has no serialize callback, so a V2
  `sum_no_overflow` rebinds by name on deserialization, where its bind reads the limit from
  `function_bind_get_decimal_width_limit` and installs the checked accumulator.
- **avg**: `avg(DATE)`, `avg(TIMESTAMP_S)` and `avg(TIMESTAMP_MS)` cast the argument to TIMESTAMP at bind, so their
  exported states record `avg(TIMESTAMP)`. V2 has no bind-time argument cast, so a V2 port registers them with their
  own argument type and widens in update: their exported states then record `avg(DATE)` etc., and states exported by
  core's `avg` no longer combine with them. Decimal averages keep the `BindDecimalArgument` cast of non-DECIMAL
  arguments, which the V2 DECIMAL wildcard resolves to DECIMAL(w,0).
- **Old plans**: `SkipBuiltInBindData` (`function_serialization.hpp`) only knows ICU's layout for struct date_part
  bind data. V2 functions rebind on deserialization instead.
- `src/optimizer/window_fusion.cpp` and `topn_window_elimination.cpp` still return early unless `core_functions` is
  loaded. topn still needs `array_length`/`generate_series` from the extension, so that guard stays for now.
