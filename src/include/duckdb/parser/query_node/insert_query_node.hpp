//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/query_node/insert_query_node.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {
class Serializer;
class Deserializer;
class OnConflictInfo;
class ExpressionListRef;
class SelectStatement;

enum class InsertColumnOrder : uint8_t;

//! The OVERWRITE clause of an INSERT: the rows replace those of the table, or of the partitions of its PARTITION
//! clause. What replacing means is up to the catalog of the table.
class InsertOverwriteInfo {
public:
	InsertOverwriteInfo();

	//! The columns of the PARTITION clause, as written
	vector<Identifier> partition_columns;
	//! The value of each column of the PARTITION clause, null for a column the rows supply
	vector<unique_ptr<ParsedExpression>> partition_values;

public:
	unique_ptr<InsertOverwriteInfo> Copy() const;
	static bool Equals(const unique_ptr<InsertOverwriteInfo> &left, const unique_ptr<InsertOverwriteInfo> &right);
	//! The clause as written after the table name, without a leading space
	string ToString() const;

	void Serialize(Serializer &serializer) const;
	static unique_ptr<InsertOverwriteInfo> Deserialize(Deserializer &deserializer);
};

//! InsertQueryNode represents an INSERT DML statement as a QueryNode,
//! enabling serialization and use as a CTE body.
class InsertQueryNode : public QueryNode {
public:
	static constexpr const QueryNodeType TYPE = QueryNodeType::INSERT_QUERY_NODE;

public:
	InsertQueryNode();

	//! The select statement to insert from
	unique_ptr<SelectStatement> select_statement;
	//! Column names to insert into
	vector<Identifier> columns;

	//! The qualified name of the table to insert to (catalog/schema/name)
	QualifiedName qualified_name;

	void SetQualifiedName(Identifier catalog, Identifier schema, Identifier name) {
		qualified_name = QualifiedName(std::move(catalog), std::move(schema), std::move(name));
	}

	//! keep track of optional returningList if statement contains a RETURNING keyword
	vector<unique_ptr<ParsedExpression>> returning_list;

	unique_ptr<OnConflictInfo> on_conflict_info;
	unique_ptr<TableRef> table_ref;
	//! The OVERWRITE clause, if any
	unique_ptr<InsertOverwriteInfo> overwrite;

	//! Whether or not this a DEFAULT VALUES
	bool default_values = false;

	//! INSERT BY POSITION or INSERT BY NAME
	InsertColumnOrder column_order;

public:
	string ToString() const override;
	bool Equals(const QueryNode *other) const override;
	unique_ptr<QueryNode> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<QueryNode> Deserialize(Deserializer &deserializer);

	//! If the INSERT statement is inserted DIRECTLY from a values list (i.e. INSERT INTO tbl VALUES (...)) this returns
	//! the expression list Otherwise, this returns NULL
	optional_ptr<ExpressionListRef> GetValuesList() const;
};

} // namespace duckdb
