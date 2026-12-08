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

Make "this subtree is evaluable by catalog C" a property of the **bound result** that the binder propagates upward, and
decide at the point where the subtree meets something non-remote.

```cpp
struct BoundStatement {
    unique_ptr<LogicalOperator> plan;
    vector<LogicalType> types;
    vector<Identifier> names;
    ExtraBoundInfo extra_info;
+   RemoteBinding remote;            // empty unless remote candidate
};

struct RemoteBinding {
    optional_ptr<Catalog> catalog;   // the single remote catalog, null = local / mixed
    unique_ptr<QueryNode> source;    // catalog-stripped, constant-folded parse tree of exactly this subtree
};
```

`CatalogPushdownResult`'s `NO_CATALOG_REFERENCED / SINGLE_REMOTE_CATALOG / UNKNOWN` lattice and `Merge` carry over
unchanged; it just becomes a field of the bind result instead of a separate traversal.

### 2.1 Leaves

* `Binder::Bind(BaseTableRef)`: the binder already resolves the entry via `GetCatalogEntry`. If the entry's catalog
  `Supports(IS_REMOTE | EXECUTE_QUERY_NODE)`, return the normal `LogicalGet` plan **and** `remote = {catalog, copy of
  the ref with catalog qualifier stripped}`.
* Table functions: `remote` set iff the function is provided by a remote catalog, otherwise `NO_CATALOG` (foldable
  arguments are folded - see 2.3). Replacement scans and views fall out for free: a view is bound by its query, so
  its result is remote iff its body is.
* `EmptyTableRef`, `ExpressionListRef`: catalog-neutral (merge identity).

### 2.2 Interior nodes

After binding its children, each `Bind*` that composes (JoinRef, SetOperationNode, SelectNode, SubqueryRef, CTE) calls

```cpp
void Binder::PropagateRemote(BoundStatement &result, const ParsedNode &node, children...);
```

* all children remote on catalog C (or neutral) **and** every bound expression of the node passes
  `C->SupportsPushdown(const Expression &)` **and** `C->SupportsPushdown(const QueryNode/TableRef &)` →
  `result.remote = {C, node.Copy() with children's sources substituted}`;
* otherwise → **seal** every remote child (2.4) and `result.remote` stays empty.

The parse-tree copy is only taken when `DatabaseManager::GetRemoteCatalogCount() > 0` (same guard as today), so local
workloads pay nothing.

The source is the *parsed* node (kept in `ExtraBoundInfo::original_expressions` style, copied before the
in-place `ExpressionBinder` mutation): remote engines receive SQL in the user's terms, not an unparsed logical plan.

### 2.3 Expressions

Expressions are bound with the existing `ExpressionBinder`. The bound `Expression` gives what the pass currently
approximates:

* **catalog attribution** - function/column bindings know their origin (remote table binding, local function, ...).
* **correlation** - `Binder::correlated_columns` already lists outer references. A correlated subquery is remote iff
  every correlated binding belongs to the same remote catalog; otherwise it is not and seals its parent (replaces
  `local_table_names`).
* **foldability** - `Expression::IsFoldable()` / `IsVolatile()` / `IsConsistent()` on the bound tree. A foldable
  subtree that the remote cannot evaluate is evaluated once with `ExpressionExecutor::TryEvaluateScalar` and
  substituted in `source` as a constant (no second bind of a copy; `SetAlwaysRequireRebind` still applies).
* **types** - new `Catalog::SupportsPushdown(const Expression &)` can reject on `return_type`/child types.

### 2.4 Sealing

Sealing converts a remote candidate into an actual remote scan:

```cpp
BoundStatement Binder::SealRemote(BoundStatement child) {
    auto ref = child.remote.catalog->RemoteExecute(context, std::move(child.remote.source));
    auto sealed = Bind(*ref);                 // LogicalGet over the remote table function
    // names/types must match what the speculative bind produced
    D_ASSERT(sealed.types == child.types && sealed.names == child.names);
    return sealed;
}
```

The speculative plan is discarded. Seal happens (a) at a join/setop/expression boundary with a non-remote side, (b) at
the end of `Binder::Bind(SQLStatement)` for a fully-remote statement. A fully-remote statement is therefore
`SELECT * FROM remote_fn(<sql>)`, byte-for-byte what the pass produces today.

Seal must restore the binder state the speculative bind touched: `bind_context` bindings for the subtree (re-register
with the sealed alias/columns), table indexes (no reuse needed - indexes are only unique, not dense), `parameters`
registered inside the subtree (copy over), and `ExtraBoundInfo`.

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

* One name-resolution, scoping and CTE implementation (the binder's). Pass shrinks from ~1,900 lines to the
  per-node `PropagateRemote` hooks and `SealRemote`.
* Views, macros, replacement scans, `SELECT * FROM remote.t` through default-table rules are visible → pushed.
* Type-aware pushdown decisions.
* Correlated-subquery handling by construction.

Costs / risks:

1. **Remote-only functions/types.** The pass never binds functions, so `SELECT remote_udf(x) FROM remote.t` works
   today. Bind-time propagation needs the function to bind locally. Mitigation (open question): when a node's FROM is
   remote and expression binding throws a `BinderException`, retry that node as an *opaque remote candidate*
   (`remote.source` = parse tree, plan = placeholder with types from a new `Catalog::DescribeRemoteQuery` hook (does not exist yet), falling back to
   the remote's own describe). Without this the redesign regresses remote-only UDFs.
2. **Binding cost.** Sealed subtrees are bound twice (speculative + sealed). Subtrees are small relative to the cost of
   a remote round trip; only incurred when a remote catalog is attached.
3. **Seal-time binder state** (2.4) is the delicate part; it needs `ExtraBoundInfo`/parameter regression tests.
4. **Prepared statements**: `Planner::PrepareSQLStatement` copies the unbound statement, rebinds on execute; no
   change, but pushed sources containing parameters must keep placeholders (`BindingMode::PREPARE`).
5. **API**: new `Catalog::SupportsPushdown(const Expression &)` (default delegating to the parsed overload where a
   parsed original exists, else `false` → conservative).

## 4. Alternatives considered

* **Status quo.** Works, but the duplication in section 1 is a permanent tax and views/macros stay invisible.
* **Post-bind logical-plan pass** (real optimizer). Sees everything, but a logical plan cannot be turned back into the
  remote's SQL without loss (aliases, dialect, original expression text, `*` expansion, qualified names).
* **Resolution-only pre-pass shared with the binder** (`Binder::ResolveCatalogs(ParsedTree)` visitor reusing the
  binder's lookup code). Smaller step that removes duplicate resolution, but still cannot see views/types. A reasonable
  fallback if phase 2 below proves too invasive.

## 5. Migration plan

0. Differential harness: run both implementations on the existing remote-pushdown test corpus (tests exercising remote catalogs, e.g. `test/sql/prepared/prepared_time_zone_remote_catalog.test`
   plus the out-of-tree quack/postgres suites) and diff the generated remote SQL.
1. Add `BoundStatement::remote`, leaf tagging, seal at statement end; handles single-remote-catalog `SELECT`s.
   Legacy pass stays default; new path behind `SET remote_binding = true` (internal).
2. Joins, set operations, subqueries (correlated and not), CTEs (incl. recursive), constant folding, mixed
   local/remote seal.
3. DML/DDL via `TryBindRemoteStatement`; move `StripCatalogName` out.
4. Flip default, delete `RemotePushdownOptimizer`. `OptimizerType::REMOTE_PUSHDOWN` remains as a deprecated no-op so
   `disabled_optimizers = 'remote_pushdown'` keeps parsing.

## 6. Open questions

* Opaque remote candidates for remote-only functions (risk 1): bind-error retry vs. an explicit
  `Catalog::BindRemoteFunction` hook.
* Should `source` be built incrementally from children (needs all binders to carry parse nodes) or copied from the
  node when the decision is made (proposed; simpler, slightly more copying)?
* Is `remote_binding` worth a user-visible setting or only a debug flag during phases 1-2?
