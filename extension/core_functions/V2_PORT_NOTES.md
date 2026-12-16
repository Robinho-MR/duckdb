# Porting core_functions to the stable V2 C API: status (WIP)

Goal: build `core_functions` against the stable C++ API only (`tools/cpp/duckdb_cpp.hpp`, as `extension/icu` already
is), so it includes nothing of the engine.

This change moves every function that **cannot** be ported with the API as of main `bef405e32c2` into core
(`src/function/...`). The functions left in `extension/core_functions` can be ported today. The port itself is a
follow-up, one directory at a time.

Audit: 299 `functions.json` entries. 99 moved to core: 86 blocked by missing API calls, 9 blocked by structural issues,
and 4 portable ones that share a source file with a blocked function (see below). 200 stay. Only `histogram_exact` and `reservoir_quantile` were judged portable among the aggregates.

Files split so portable code stays in the extension: `math/numeric.cpp` (abs/ceil/floor/trunc/round/round_even moved
to `src/function/scalar/math/numeric_rounding.cpp`), `generic/system_functions.cpp` (`version` stays in
`version.cpp`), `generic/type_functions.cpp` (`make_type` stays in `make_type.cpp`), `random/random.cpp`
(`uuid_extract_*` stays in `uuid_extract.cpp`). Portable but moved because they share a file: `list_distinct`/`list_unique`
(`list_aggregates.cpp`, with `list_aggregate`), `is_histogram_other_bin` (`binned_histogram.cpp`, with
`histogram`), `histogram_exact` (`histogram.cpp`).

## Why the moved functions cannot be ported yet

### Missing API calls (could be added to the V2 API)

The VARIANT vector reader/writer this port needed is now in the stable C++ API: Robinho-MR/duckdb#484 adds `VariantReader` / `VariantNode` / `VariantWriter` to `tools/cpp`, composed from existing V2 calls (one owned `Value` per row), and this branch is stacked on it. `variant_group_object` stays blocked only by the aggregate state-layout and arena gaps below.

| Missing call / capability | Functions |
| --- | --- |
| **Aggregate state layout / export** (`get_state_type`; the V2 builder never sets it, `capi_v2_func_aggregate.cpp`). Without it `EXPORT_STATE`, `finalize()` and `combine_aggr()` throw, and the aggregate drops out of perfect-hash aggregation, state spilling, partial-aggregate pushdown, aggregate reuse, grouping-sets and common-subplan merging. | every aggregate below except `mode`/`entropy`/`histogram`: avg, favg, corr, covar_pop/samp, sem, stddev_pop/samp, var_pop/samp, approx_count_distinct, arg_min/arg_max (+ `_null`, `_nulls_last`), bit_and/or/xor, bitstring_agg, bool_and/or, count_if, kahan_sum, kurtosis(_pop), product, skewness, string_agg, sum, sum_no_overflow, approx_quantile, approx_top_k, lttb, mad, median, quantile_cont/disc, list, regr_*, variant_group_object |
| **Arena allocator in update/combine/finalize** (`AggregateInputData::allocator`). malloc + destroy works, but a destructor alone disables spilling, perfect hash and the streaming window. | arg_min/max (incl. N heap), bit_* on BIT, string_agg, sum/avg on BIGNUM and wide DECIMAL, list, approx_quantile, approx_top_k, lttb, quantile_*, median, mad, variant_group_object |
| **Window callbacks** (`window_batch`, `init_window_state`) and the `is_holistic` / `allows_window_trees` properties. Without them framed windows fall back to segment trees or naive recompute (big-O loss). | quantile_cont/disc, median, mad, mode |
| **Aggregate stats callback can't see the input cardinality or change the bound function** | sum, count_if (result min/max, int64 fast path), avg (HUGEINT input), list (list-length bounds) |
| **Write bind data from the stats callback** (stats are const there, and `CV2FunctionData::Copy` shares one handle across copies) | bitstring_agg (min/max from stats; `domain_optimizer.cpp` also checks `HasStatisticsCallback()`), stats |
| **Generic DECIMAL parameter type** (DECIMAL without width/scale; an ANY overload has cast score 5 and captures every non-exact type, which changes overload resolution) | `@`/abs, ceil, floor, trunc, round, round_even |
| **`integer_rounding` argument property** (`RoundsToInteger`, read by `monotone_preimage.cpp`) | ceil, floor, trunc |
| **Stats callback can't rewrite the expression** (`expr_ptr`) | abs (dropped for inputs >= 0); isnan stays in the extension but loses its fold-to-false |
| **Transaction start timestamp in `Context`** (getting it through SQL is circular: ICU itself calls `get_current_timestamp()`) | get_current_timestamp, age (unary form) |
| **Schema-qualified `ReplaceCall`** (today it only resolves names in the function's own schema) and zero-copy VARCHAR<->BLOB (no heap-reference API; `regex_range_filter.cpp` inserts `encode()` automatically) | encode, decode |
| **Fold the call to a constant at bind** (e.g. `BindInput::ReplaceWithConstant(Value)`) | typeof, get_type, can_cast_implicitly |
| **Turn the call into a cast at bind** (`ReplaceWithCast`); the SQL exporter emits `cast_to_type(x, NULL::T)` and expects a cast back | cast_to_type |
| **Client `RandomEngine` / seed** (`setseed` also seeds SAMPLE: `plan_sample.cpp`, `sampling_pushdown.cpp`) | random, setseed, uuid/gen_random_uuid, uuidv4, uuidv7 |
| **Client state in `Context`**: query text, search path with default and implicit entries, default database, transaction id | current_query, current_schema, current_schemas, current_database, in_search_path, txid_current |
| **Autoload an extension by setting name** (the value lookup itself works through `Config::TryGetOption`) | current_setting |
| **Common supertype + bind-time argument casts + sort-key create/decode** | least, greatest |
| **Filter-prune callback** (perf only) | `^@` / starts_with |
| **Full engine `VectorType`** (V2 collapses SEQUENCE/FSST/SHREDDED/... to OTHER) | vector_type |
| **Bind a function by name and execute it on element vectors** (collations: default_collation, NOCASE/ICU, interval normalization; `PUSH_COMBINABLE` would collate the output too) | list_sort, list_reverse_sort, list_grade_up |
| **Rewrite the call into an arbitrary expression** (`bind_expression`; `ReplaceCall` only forwards a subset of the arguments) | switch (lazy CASE) |
| **Flag the binder** (`Binder::SetExtractsEmptyMemberName`, checked by the storage manager) | union_extract |

### Structural (needs a design change, not just a new call)

- **Lambdas**: list_transform, list_filter, list_reduce, and the lambda infrastructure (`lambda_functions.cpp`, now
  `src/function/lambda_functions.cpp`). V2 has no lambda parameters and no `BoundLambdaExpression`. The engine casts
  their bind data or special-cases them: `list_comprehension_rewrite.cpp`, `collation_binding.cpp` (core binds
  `list_transform` with a lambda to push nested collations), `bind_function_expression.cpp` (`list_reduce` rebind),
  `bind_star_expression.cpp`, `bound_function_expression.cpp`, `propagate_function.cpp`.
- **Invoking another aggregate**: list_aggregate (`list_aggr`, ...) binds any catalog aggregate and drives its
  states. V2 can register an aggregate but cannot look one up or call it.
- **Mandatory multi-stage aggregate rewrite**: mode, entropy and histogram use `SetRewriteCallback` (MANDATORY)
  through `FrequencyAggregateRewrite`, which builds bound expressions and aggregate stages
  (`aggregate_rewrite.hpp`, `multi_stage_aggregate_rewriter.cpp`).
- **alias**: needs the argument expression's name, the call's own alias at exec, `RequiresExpressionNames` and an
  unbind hook (`sql_export_functions.cpp`, `window_range_info.cpp`).
- **index_key**: reads storage/ART internals and calls `RegisterDBRead` on the binder.

## Caveats for the functions that stay (portable, but not free)

- **No template types and no bind-time argument casts.** Functions with `TEMPLATE` unification (list_value,
  list_has_*, map_*, flatten, list_distinct, ...) or incomplete `ARRAY(T, ?)` parameters (array_distance and
  friends) must take ANY, compute the common type (`duckdb_v2_factory_create_common_type`; not wrapped in C++
  yet), and `Vector::Cast` in exec. The optimizer no longer sees those casts. When typed overloads exist next to the
  ANY one, the ANY overload (cast score 5) wins over implicit casts. Adding `resolve_types_set_arg_type` (proposed in
  fork PR #429, now duckdb/duckdb#30446) would remove most of this. It first needs a plan-serialization fix:
  `FunctionSerializer` writes the resolved argument types and reselects the overload with them on load, so a resolved
  type that does not implicitly cast to the declared one finds no overload (relassert failure on #30446). The fix is
  to serialize the pre-resolve argument types for overload selection, or to rerun resolve types on load.
- **Engine helpers have to be duplicated** (as ICU did): Date/Timestamp/Interval arithmetic, StrfTime, Hugeint and
  Decimal casts, sort keys, string utilities, `VectorOperations::Hash`.
- **Stats callbacks** can still produce exact min/max (date_part, year, ..., list lengths), but can't swap the
  implementation (e.g. instr loses its ASCII fast path).
- **Aliases** have to be registered as separate functions (no `alias_of`). V2 functions default to fallible, and
  `BindInput` can't change fallibility per call.
- **Old plans**: `SkipBuiltInBindData` (`function_serialization.hpp`) only knows ICU's layout for struct date_part
  bind data. V2 functions rebind on deserialization instead.
- `src/optimizer/window_fusion.cpp` and `topn_window_elimination.cpp` still return early unless `core_functions` is
  loaded. topn still needs `array_length`/`generate_series` from the extension, so that guard stays for now.
