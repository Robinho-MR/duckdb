# Design: bind-time remote propagation

Status: implemented, see "Implementation status" in section 5. Replaced the `RemotePushdownOptimizer` optimizer pre-pass.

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

A bind of a remote table does **not** build a plan, and does not compute a schema. It returns a *lazy bind result*: just
the catalog, the parse tree of the subtree, and the set of table names/aliases the subtree introduces into scope.
Parents carry it upward as long as they stay on the same catalog. A real bind happens exactly once, on the largest
subtree that remained lazy - when we reach the root, or meet a different catalog / a local operand. Output names and
types exist only after that real bind, so there is never a locally-computed schema that could diverge from the remote's.

```cpp
struct LazyRemoteBind {
    Catalog &catalog;                // the single remote catalog
    unique_ptr<TableRef> source;     // catalog-stripped, constant-folded parse tree of exactly this subtree
    identifier_set_t scope_names;    // table names/aliases visible to parents (for correlation checks)
};

struct BoundStatement {
    unique_ptr<LogicalOperator> plan;        // empty while lazy
+   unique_ptr<LazyRemoteBind> lazy;         // set instead of plan; types/names are NOT valid while lazy
    vector<LogicalType> types;
    vector<Identifier> names;
    ExtraBoundInfo extra_info;
};
```

`CatalogPushdownResult`'s `NO_CATALOG_REFERENCED / SINGLE_REMOTE_CATALOG / UNKNOWN` lattice and `Merge` carry over: a
lazy result *is* `SINGLE_REMOTE_CATALOG`, a planned one is `NO_CATALOG_REFERENCED`/`UNKNOWN`.

Nothing speculative is built: no discarded plan, no binder state (`bind_context`, table indexes, parameters) to undo.

### 2.1 Leaves

* `Binder::Bind(BaseTableRef)`: the binder already resolves the entry via `GetCatalogEntry` (its own catalog / schema /
  search-path logic, so ambiguity handling cannot drift). If the entry's catalog `Supports(IS_REMOTE |
  EXECUTE_QUERY_NODE)`, return `lazy = {catalog, ref with catalog qualifier stripped, {alias or table name}}`. Columns are
  not read.
* Views and macros are expanded by the binder before it decides, so a local view over remote tables is lazy iff its
  body is. A remote table function is lazy; everything else is planned as today.
* `EmptyTableRef`, `ExpressionListRef`: neutral - they adopt the catalog of whatever they are combined with.

### 2.2 Interior nodes

Lazy-aware binders (JoinRef, SubqueryRef, SetOperationNode, SelectNode, CTE) bind their children and look at
`child.lazy`. Because a lazy child has no schema, the node cannot bind its expressions against it; the decision is made
on the parse tree, exactly as the pass does today but with the binder's scoping:

* **all children lazy on the same catalog (or neutral)**, and the node passes `C->SupportsPushdown(const QueryNode &/
  TableRef &)`, and each of its parsed expressions passes `C->SupportsPushdown(const ParsedExpression &)` and the
  correlation check (2.3) → the node is itself lazy: `source = node.Copy()` with the children's sources substituted.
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
workloads pay nothing.

### 2.3 Expressions

Expressions that reference columns cannot be bound while the child is lazy, so they are analyzed on the parse tree. What
the binder contributes over the current pass:

* **scoping / correlation** - the binder's own scope stack replaces `local_table_names`. A lazy result exposes no
  columns, not even names, so attribution works on qualifiers and on the *outer* scope, whose planned bindings do know
  their columns:
  * a column qualified with a name in a lazy child's `scope_names` is remote;
  * a column qualified with a name that resolves to a planned outer binding is correlated with a local table → the
    subtree is materialized;
  * an unqualified column is left to the remote *unless* its name matches a column of a planned binding in an enclosing
    scope (the remote's own FROM would shadow it, but we cannot tell) → materialize. At the top level there is no
    enclosing scope, so this never triggers.
* **foldability** - column-free subtrees are bound standalone (`ConstantBinder`, as `TryConstantFold` does now),
  evaluated once with `ExpressionExecutor::TryEvaluateScalar` and substituted in `source` as a constant;
  `SetAlwaysRequireRebind` still applies. Volatile/inconsistent rules unchanged.
* **types** - not available to the pushdown decision. A catalog that must refuse on types cannot do so during lazy
  propagation (it can still refuse at materialization by erroring or by the remote rejecting the query).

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

The catalog strippers now live in `CatalogNameStripper` (`src/parser/catalog_name_stripper.cpp`), built on
`ParsedExpressionIterator`; they are used by the analyzer, `bind_create.cpp` and ducklake `ducklake_schema_entry.cpp`.

## 3. What this buys / costs

Buys:

* One name-resolution, scoping and CTE implementation (the binder's). The pass shrinks from ~1,900 lines to the
  per-node lazy hooks and `Materialize`.
* Views, macros and replacement scans are visible, so they are pushed.
* No locally-computed schema: names/types (and column names) come only from the real bind, so no lazy/real mismatch.
* Remote-only functions keep working: lazy nodes never bind functions, same as today.
* No speculative plan: no double bind and no binder state to restore.

Costs / risks:

1. **No type-aware pushdown decisions.** Without a schema the decision is parse-level, as today. Type-aware vetoes would
   need an optional describe-the-subtree call at materialization.
2. **Conservative unqualified-column rule.** Without remote column names, a subquery whose unqualified column shares a
   name with an enclosing planned binding is materialized even if the remote would have resolved it itself. This
   loses some pushdown for correlated subqueries, never correctness. Needs differential tests against the current pass
   (phase 0).
3. **Multiple consumers.** A lazy CTE/view referenced twice must be materialized once per reference (or once and
   shared) - the rule is "materialize on second use" until a shared-materialization story exists.
4. **Prepared statements**: `Planner::PrepareSQLStatement` copies the unbound statement and rebinds on execute; no
   change, but pushed sources containing parameters must keep placeholders (`BindingMode::PREPARE`).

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

### Implementation status

The `RemotePushdownOptimizer` is gone: the optimizer no longer has a pre-pass, `OptimizerType::REMOTE_PUSHDOWN` only
remains so that `disabled_optimizers = 'remote_pushdown'` (and `enable_optimizer = false`) still disable the pushdown.
`Planner::CreatePlan` calls `Binder::EnableRemoteBinding(statement)`, and `Binder::Bind(SQLStatement &)` calls
`TryRemoteStatement` (`bind_remote.cpp`) for SELECT, INSERT, UPDATE, DELETE, MERGE, CREATE, DROP, ALTER and EXPLAIN, but
only when a remote catalog is attached.

Native in the binder:

* `Binder::BindLazy(TableRef / QueryNode)` carries the `CatalogPushdownResult` lattice upwards through base tables,
  joins, FROM subqueries and select nodes, and decides on the statement as a whole.
* Table references are resolved with the binder's own `BindTableName` + `GetEntry` (`ResolveRemoteTable`), everywhere,
  including inside CTEs, set operations, subquery expressions and DML targets.
* A fully remote statement is replaced by `SELECT * FROM <RemoteExecute ref>`.

Moved, not rewritten: the remaining analysis lives in `RemoteBindAnalyzer` (`remote_bind_analyzer.cpp`, previously the
optimizer class), which the binder drives. It still contains:

* expression analysis and constant folding,
* CTEs, set operations, table functions, VALUES and other table references,
* DML/DDL analysis, including DDL target and function resolution (which still use their own search-path logic).

Deviations from section 2:

* A lazy result is never bound, so it is returned as a `CatalogPushdownResult` instead of being stored in
  `BoundStatement`; `Unknown` means "bind eagerly". `Bind(TableRef &)` is untouched.
* Only whole statements are pushed (plus the partial set-operation / INSERT ... SELECT pushdown `RemoteBindAnalyzer`
  already performed), as the optimizer did.
* An unqualified table name is resolved by the binder (first match in the search path), whereas the optimizer treated a
  local entry anywhere in the search path as blocking pushdown.

Validation: `test/api/test_remote_binding.cpp` checks the remote queries pushed for about 80 statements (SELECT shapes,
DML, DDL, EXPLAIN, views, macros, correlated subqueries, set operations, CTEs, ...) against a mock remote catalog. The
expectations were recorded from the optimizer before it was removed, and the binder was verified to produce identical
pushed SQL and results while both implementations existed. The pre-existing remote-catalog C++ tests pass.

Left: rewrite the delegated analysis in `RemoteBindAnalyzer` as native binder logic (phases 2-3 above) and give DDL
target / function resolution the binder's resolver. The out-of-tree ducklake extension is adapted with
`.github/patches/extensions/ducklake/0035-catalog-name-stripper.patch`.

## 6. Open questions

* Optional type-aware veto at materialization (risk 1) - worth it, or leave to the remote?
* Should `source` be built incrementally from children or copied from the parsed node when the decision is made
  (proposed; simpler, slightly more copying)?
* Where does a lazy result materialize when its parent is a not-yet-converted binder: at `Bind(TableRef &)` (proposed)
  or at the parent's first plan access?
