# Design: bind-time remote propagation

Status: proposal (no code changes). Replaces `RemotePushdownOptimizer` (`src/optimizer/remote_pushdown_optimizer.cpp`).

## 1. Problem

`RemotePushdownOptimizer` is not an optimizer. It runs from `Planner::CreatePlan` (via `Optimizer::OptimizeStatement`)
**before** the binder, on the unbound `SQLStatement`, and rewrites parse trees: it finds the largest subtrees that
reference a single remote catalog and replaces them with `catalog->RemoteExecute(...)` table refs.

Because it runs before binding, it has to re-implement what the binder already knows (1,900 lines, 10 `Rewrite*`
families):

| Binder knowledge | Re-implemented in the pass as |
|---|---|
| catalog / schema / search path resolution | `ResolveQualification`, `LookupEntry`, `FindRemoteCatalogsInSearchPath`, `EntryExistsInLocalCatalog` ("the same ambiguity resolution the binder does") |
| `BindContext` scoping, aliases, correlated columns | `local_table_names`, `TrackLocalTable`, `RefersToLocalTable` |
| CTE bindings | `cte_results`, `RefersToCTE`, child optimizers per CTE |
| expression binding / foldability | `TryConstantFold` (binds a *copy* with `ConstantBinder`), `AnalyzeExpression` per expression class |
| DDL target resolution | `ResolveDDLTarget`, `RewriteStatement(Create/Drop/Alter)` |

Consequences:

* Two name-resolution implementations that must agree forever (struct field vs. catalog qualifier, nested schemas, ...).
* The pass cannot see through **views, macros, replacement scans or table-function results** - all of them are only
  expanded at bind time. A local view over remote tables is never pushed down.
* No type information, so a catalog cannot refuse a pushdown because of an argument/result *type*. `SupportsPushdown`
  only sees parse nodes.
* Constant folding happens in the pass (and calls `SetAlwaysRequireRebind`), then the binder binds again.

## 2. Idea

A bind of a remote table does **not** build a plan. It returns a *lazy bind result*: the catalog, the parse tree of the
subtree, and the output schema (names/types, taken from the remote `TableCatalogEntry`). Parents carry it upward as long
as they stay on the same catalog. A real bind happens exactly once, on the largest subtree that remained lazy - when we
reach the root, or meet a different catalog / a local operand.

```cpp
struct LazyRemoteBind {
    Catalog &catalog;                // the single remote catalog
    unique_ptr<TableRef> source;     // catalog-stripped, constant-folded parse tree of exactly this subtree
};

struct BoundStatement {
    unique_ptr<LogicalOperator> plan;        // empty while lazy
+   unique_ptr<LazyRemoteBind> lazy;         // set instead of plan
    vector<LogicalType> types;               // always valid, also while lazy
    vector<Identifier> names;                // always valid, also while lazy
    ExtraBoundInfo extra_info;
};
```

`CatalogPushdownResult`'s `NO_CATALOG_REFERENCED / SINGLE_REMOTE_CATALOG / UNKNOWN` lattice and `Merge` carry over: a
lazy result *is* `SINGLE_REMOTE_CATALOG`, a planned one is `NO_CATALOG_REFERENCED`/`UNKNOWN`.

Nothing speculative is built, so there is no discarded plan and nothing to undo: the binder state (`bind_context`,
table indexes, parameters) is only touched by the one real bind.

### 2.1 Leaves

* `Binder::Bind(BaseTableRef)`: the binder already resolves the entry via `GetCatalogEntry`. If the entry's catalog
  `Supports(IS_REMOTE | EXECUTE_QUERY_NODE)`, return `{lazy = {catalog, ref with catalog qualifier stripped}, types,
  names}` from the entry's columns. Schema and name resolution are the binder's own, so ambiguity handling cannot drift.
* Views and macros are expanded by the binder before it decides, so a local view over remote tables is lazy iff its
  body is. A remote table function is lazy; everything else is planned as today (foldable arguments are folded, 2.3).
* `EmptyTableRef`, `ExpressionListRef`: neutral - they adopt the catalog of whatever they are combined with.

### 2.2 Interior nodes

Lazy-aware binders (JoinRef, SubqueryRef, SetOperationNode, SelectNode, CTE) bind their children and look at
`child.lazy`:

* **all children lazy on the same catalog (or neutral)**: bind the node's *expressions only* - against the children's
  names/types, with the existing `ExpressionBinder`, no `LogicalOperator` is created - to learn their types, foldability
  and correlation (2.3). If every expression passes `C->SupportsPushdown(const Expression &)` and the node passes
  `C->SupportsPushdown(const QueryNode &/TableRef &)`, the node is itself lazy: `source = node.Copy()` with the
  children's sources substituted, `types/names` from the bound expressions. No plan is built.
* **otherwise**: *materialize* each lazy child, then bind the node normally.

```cpp
BoundStatement Binder::Materialize(BoundStatement lazy_child) {
    auto ref = lazy_child.lazy->catalog.RemoteExecute(context, std::move(lazy_child.lazy->source));
    return Bind(*ref);   // the one real bind: a table function scan over the remote query
}
```

Safe default for migration: `Binder::Bind(TableRef &)` keeps today's signature and materializes any lazy result before
returning. Only the lazy-aware callers use `BindLazy(TableRef &)`. Binders that have not been converted therefore never
see a lazy result, and each node type can be converted independently.

The parse-tree copy is only taken when `DatabaseManager::GetRemoteCatalogCount() > 0` (same guard as today), so local
workloads pay nothing. `source` is the *parsed* node (copied before the in-place `ExpressionBinder` mutation): remote
engines receive SQL in the user's terms, not an unparsed logical plan.

### 2.3 Expressions

Expressions are bound with the existing `ExpressionBinder`, only for analysis while the node is lazy; the bound tree is
dropped when the node stays lazy and rebuilt by the real bind otherwise. The bound `Expression` gives what the pass
currently approximates:

* **catalog attribution** - column bindings resolve to the lazy child's bindings.
* **correlation** - `Binder::correlated_columns` already lists outer references. A correlated subquery stays lazy iff
  every correlated binding belongs to the same lazy catalog (replaces `local_table_names`).
* **foldability** - `Expression::IsFoldable()` / `IsVolatile()` / `IsConsistent()` on the bound tree. A foldable
  subtree that the remote cannot evaluate is evaluated once with `ExpressionExecutor::TryEvaluateScalar` and
  substituted in `source` as a constant (no second bind of a copy; `SetAlwaysRequireRebind` still applies).
* **types** - new `Catalog::SupportsPushdown(const Expression &)` can reject on `return_type`/child types.

### 2.4 Where a lazy result ends

Materialization happens (a) when a lazy-aware node meets a planned or different-catalog operand, (b) when a node fails a
`SupportsPushdown` check, (c) at the end of `Binder::Bind(SQLStatement)` for a fully remote statement. In case (c) the
statement is `SELECT * FROM remote_fn(<sql>)`, byte-for-byte what the pass produces today.



### 2.5 DML / DDL

`Bind(InsertStatement/Update/Delete/Merge/Create/Drop/Alter)` already resolves its target through the binder. Add a
cheap `Binder::TryBindRemoteStatement(SQLStatement &)` at the top of those entry points: resolve the target catalog
(binder logic, no plan building); if it `Supports(EXECUTE_STATEMENT)` and `VerifyStatementSupport` passes, the nested
query parts are bound first (so subquery sources can be pushed or sealed) and the statement is sent through
`RemoteExecute(SQLStatement)`. This replaces `ResolveDDLTarget` / `DDLTarget` and removes the second target resolver.

### 2.6 Static helpers

`StripCatalogName(...)` is used outside the pass (`bind_create.cpp`, ducklake `ducklake_schema_entry.cpp`). Move them
to a `CatalogNameStripper` utility (`src/parser/`), unchanged.

## 3. What this buys / costs

Buys:

* One name-resolution, scoping and CTE implementation (the binder's). The pass shrinks from ~1,900 lines to the
  per-node lazy hooks and `Materialize`.
* Views, macros and replacement scans are visible, so they are pushed.
* Type-aware pushdown decisions.
* Correlated-subquery handling by construction.
* No speculative plan: no double bind of the pushed subtree and no binder state to restore on materialization.

Costs / risks:

1. **Remote-only functions/types.** The pass never binds functions, so `SELECT remote_udf(x) FROM remote.t` works
   today. Analysis-binding a lazy node's expressions needs the function to bind locally. Mitigation (open question):
   when expression binding of a node over lazy children throws a `BinderException`, keep the node lazy but *opaque*:
   its `types/names` come from a new `Catalog::DescribeRemoteQuery` hook (does not exist yet), and it can only be
   combined with other lazy nodes of the same catalog after a successful describe. Without this the redesign
   regresses remote-only UDFs.
2. **Lazy schema must match the real one.** `types/names` of a lazy result are computed locally (entry columns +
   bound expressions) and the materialized scan reports the remote's own. Materialization compares them and
   fails/casts on mismatch (e.g. remote type mapping), instead of silently changing the schema parents bound against.
3. **Multiple consumers.** A lazy CTE/view referenced twice must be materialized once per reference (or once and
   shared) - the rule is "materialize on second use" until a shared-materialization story exists.
4. **Prepared statements**: `Planner::PrepareSQLStatement` copies the unbound statement and rebinds on execute; no
   change, but pushed sources containing parameters must keep placeholders (`BindingMode::PREPARE`).
5. **API**: new `Catalog::SupportsPushdown(const Expression &)` (default: delegate to the parsed overload on the
   expression's original, else `false` → conservative).

## 4. Alternatives considered

* **Status quo.** Works, but the duplication in section 1 is a permanent tax and views/macros stay invisible.
* **Post-bind logical-plan pass** (real optimizer). Sees everything, but a logical plan cannot be turned back into the
  remote's SQL without loss (aliases, dialect, original expression text, `*` expansion, qualified names).
* **Resolution-only pre-pass shared with the binder** (`Binder::ResolveCatalogs(ParsedTree)` visitor reusing the
  binder's lookup code). Smaller step that removes duplicate resolution, but still cannot see views/types. A reasonable
  fallback if phase 2 below proves too invasive.

## 5. Migration plan

0. Differential harness: run both implementations on the existing remote-catalog tests (e.g.
   `test/sql/prepared/prepared_time_zone_remote_catalog.test`, plus the out-of-tree quack/postgres suites) and diff the
   generated remote SQL.
1. Add `BoundStatement::lazy`, `BindLazy`, `Materialize`; `Bind(TableRef &)` materializes so nothing else changes.
   Convert `BaseTableRef` and the statement root; handles single-remote-catalog `SELECT`s. Legacy pass stays default;
   new path behind an internal `remote_binding` flag.
2. Convert JoinRef, SubqueryRef, SetOperationNode, SelectNode, CTEs (incl. recursive) one at a time - each is
   independently safe because unconverted callers get a materialized result.
3. DML/DDL via `TryBindRemoteStatement`; move `StripCatalogName` out.
4. Flip default, delete `RemotePushdownOptimizer`. `OptimizerType::REMOTE_PUSHDOWN` remains as a deprecated no-op so
   `disabled_optimizers = 'remote_pushdown'` keeps parsing.

## 6. Open questions

* Opaque lazy nodes for remote-only functions (risk 1): bind-error retry vs. an explicit `Catalog::BindRemoteFunction`
  hook.
* Should `source` be built incrementally from children or copied from the parsed node when the decision is made
  (proposed; simpler, slightly more copying)?
* Where does a lazy result materialize when its parent is a not-yet-converted binder: at `Bind(TableRef &)` (proposed)
  or at the parent's first plan access?
