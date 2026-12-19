#include "duckdb/main/capi_v2/capi_v2_internal.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb::capiv2;

DUCKDB_V2_ERROR duckdb_v2_connection_create(duckdb_v2_instance_handle instance, duckdb_v2_connection_handle *out_conn,
                                            duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(instance);
	DUCKDB_CHECK_ARG(out_conn);
	*out_conn = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &instance_wrapper = *Convert(instance);
		auto connection = duckdb::make_uniq<CV2Connection>(instance_wrapper.GetDatabase());
		*out_conn = Convert(connection.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_create_in_transaction(duckdb_v2_context_handle ctx,
                                                           duckdb_v2_connection_handle *out_conn,
                                                           duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(ctx);
	DUCKDB_CHECK_ARG(out_conn);
	*out_conn = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &context = Convert(ctx)->context;
		auto connection = duckdb::make_uniq<CV2Connection>(duckdb::Connection::CreateInTransaction(context));
		*out_conn = Convert(connection.release());
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_random_next_seed(duckdb_v2_context_handle context, uint64_t *seed,
                                                   duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(seed);
	return WithErrorHandler(err, [&]() {
		auto &random_engine = duckdb::RandomEngine::Get(Convert(context)->context);
		duckdb::lock_guard<duckdb::mutex> guard(random_engine.lock);
		*seed = random_engine.NextSeed();
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_random_set_seed(duckdb_v2_context_handle context, uint64_t seed,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	return WithErrorHandler(err, [&]() {
		auto &random_engine = duckdb::RandomEngine::Get(Convert(context)->context);
		duckdb::lock_guard<duckdb::mutex> guard(random_engine.lock);
		random_engine.SetSeed(seed);
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_interrupt_check(duckdb_v2_context_handle context, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	return WithErrorHandler(err, [&]() { Convert(context)->context.FastInterruptCheck(); });
}

DUCKDB_V2_ERROR duckdb_v2_context_get_transaction_start_time(duckdb_v2_context_handle context, int64_t *micros,
                                                             duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(micros);
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		if (!client.transaction.HasActiveTransaction()) {
			throw duckdb::InvalidInputException("duckdb_v2_context_get_transaction_start_time: no active transaction");
		}
		*micros = duckdb::MetaTransaction::Get(client).start_timestamp.value;
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_get_query_text(duckdb_v2_context_handle context, duckdb_v2_value_handle *out_text,
                                                 duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(out_text);
	*out_text = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		if (!client.HasActiveQuery()) {
			throw duckdb::InvalidInputException("duckdb_v2_context_get_query_text: the context runs no statement");
		}
		*out_text = Convert(new duckdb::Value(client.GetCurrentQuery()));
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_get_transaction_id(duckdb_v2_context_handle context, uint64_t *id,
                                                     duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(id);
	return WithErrorHandler(err, [&]() {
		auto &client = Convert(context)->context;
		if (!client.transaction.HasActiveTransaction()) {
			throw duckdb::InvalidInputException("duckdb_v2_context_get_transaction_id: no active transaction");
		}
		*id = duckdb::MetaTransaction::Get(client).global_transaction_id;
	});
}

DUCKDB_V2_ERROR duckdb_v2_context_get_default_database(duckdb_v2_context_handle context,
                                                       duckdb_v2_value_handle *out_name,
                                                       duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(out_name);
	*out_name = nullptr;
	return WithErrorHandler(err, [&]() {
		auto name = duckdb::DatabaseManager::GetDefaultDatabase(Convert(context)->context);
		*out_name = Convert(new duckdb::Value(name.GetIdentifierName()));
	});
}

//! A search path entry as STRUCT("catalog" VARCHAR, "schema" VARCHAR): the catalog is NULL when the entry names none
static auto SearchPathEntryValue(const duckdb::CatalogSearchEntry &entry) -> duckdb::Value {
	duckdb::child_list_t<duckdb::Value> fields;
	auto &catalog = entry.GetCatalog();
	fields.emplace_back("catalog", duckdb::IsInvalidCatalog(catalog) ? duckdb::Value(duckdb::LogicalType::VARCHAR)
	                                                                 : duckdb::Value(catalog.GetIdentifierName()));
	fields.emplace_back("schema", duckdb::Value(entry.GetSchemaName()));
	return duckdb::Value::STRUCT(std::move(fields));
}

DUCKDB_V2_ERROR duckdb_v2_context_get_search_path(duckdb_v2_context_handle context, DUCKDB_V2_SEARCH_PATH part,
                                                  duckdb_v2_value_handle *out_path, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(context);
	DUCKDB_CHECK_ARG(out_path);
	*out_path = nullptr;
	return WithErrorHandler(err, [&]() {
		auto &search_path = *duckdb::ClientData::Get(Convert(context)->context).catalog_search_path;
		duckdb::vector<duckdb::Value> entries;
		switch (part) {
		case DUCKDB_V2_SEARCH_PATH_DEFAULT:
			entries.push_back(SearchPathEntryValue(search_path.GetDefault()));
			break;
		case DUCKDB_V2_SEARCH_PATH_SET:
			for (auto &entry : search_path.GetSetPaths()) {
				entries.push_back(SearchPathEntryValue(entry));
			}
			break;
		case DUCKDB_V2_SEARCH_PATH_FULL:
			for (auto &entry : search_path.Get()) {
				entries.push_back(SearchPathEntryValue(entry));
			}
			break;
		default:
			throw duckdb::InvalidInputException("duckdb_v2_context_get_search_path: unknown search path part %d",
			                                    static_cast<int>(part));
		}
		duckdb::child_list_t<duckdb::LogicalType> entry_type {{"catalog", duckdb::LogicalType::VARCHAR},
		                                                      {"schema", duckdb::LogicalType::VARCHAR}};
		*out_path = Convert(new duckdb::Value(
		    duckdb::Value::LIST(duckdb::LogicalType::STRUCT(std::move(entry_type)), std::move(entries))));
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_destroy(duckdb_v2_connection_handle *conn) {
	return WithErrorHandler(nullptr, [&]() {
		if (!conn) {
			return;
		}
		if (*conn) {
			delete Convert(*conn);
			*conn = nullptr;
		}
	});
}

// ---------------------------------------------------------------------------
// Query process management
// ---------------------------------------------------------------------------

DUCKDB_V2_ERROR duckdb_v2_connection_interrupt(duckdb_v2_connection_handle conn, duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	return WithErrorHandler(err, [&]() {
		// Record that the cancellation was user-initiated.
		auto &context = *Convert(conn)->context;
		GetBusySlot(context)->cancel_requests.fetch_add(1);

		// ClientContext::Interrupt is an atomic store; safe to call from any thread
		context.Interrupt();
	});
}

DUCKDB_V2_ERROR duckdb_v2_connection_progress_get(duckdb_v2_connection_handle conn, double *out_percentage,
                                                  uint64_t *out_rows_processed, uint64_t *out_total_rows_to_process,
                                                  duckdb_v2_error_info_handle *err) {
	DUCKDB_CHECK_ARG(conn);
	DUCKDB_CHECK_ARG(out_percentage);
	DUCKDB_CHECK_ARG(out_rows_processed);
	DUCKDB_CHECK_ARG(out_total_rows_to_process);
	return WithErrorHandler(err, [&]() {
		auto progress = Convert(conn)->context->GetQueryProgress();
		*out_percentage = progress.GetPercentage();
		*out_rows_processed = progress.GetRowsProcessed();
		*out_total_rows_to_process = progress.GetTotalRowsToProcess();
	});
}
