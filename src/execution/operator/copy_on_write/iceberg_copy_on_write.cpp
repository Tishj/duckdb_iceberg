#include "execution/operator/copy_on_write/iceberg_copy_on_write.hpp"
#include "execution/operator/copy_on_write/iceberg_copy_on_write_operators.hpp"

#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/window/rows_functions.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "catalog/rest/catalog_entry/table/iceberg_table.hpp"
#include "catalog/rest/catalog_entry/table/iceberg_table_schema_version.hpp"
#include "catalog/rest/transaction/iceberg_transaction_data.hpp"
#include "planning/iceberg_multi_file_list.hpp"
#include "planning/iceberg_multi_file_reader.hpp"

namespace duckdb {

namespace {

//! The statement's scan or MERGE has already been planned. Expose its output to the logical rewrite as a leaf.
class LogicalCopyOnWriteSource : public LogicalExtensionOperator {
public:
	LogicalCopyOnWriteSource(TableIndex table_index, PhysicalOperator &source)
	    : table_index(table_index), source(source) {
	}

	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override {
		return source;
	}

	vector<ColumnBinding> GetColumnBindings() override {
		return GenerateColumnBindings(table_index, source.GetTypes().size());
	}

	string GetExtensionName() const override {
		return "iceberg_copy_on_write_source";
	}

protected:
	void ResolveTypes() override {
		types = source.GetTypes();
	}

private:
	TableIndex table_index;
	PhysicalOperator &source;
};

//! The physical counters, file filter and lineage check all forward their child's columns.
class LogicalCopyOnWritePassthrough : public LogicalExtensionOperator {
public:
	explicit LogicalCopyOnWritePassthrough(unique_ptr<LogicalOperator> child) {
		children.push_back(std::move(child));
	}

	vector<ColumnBinding> GetColumnBindings() override {
		return children[0]->GetColumnBindings();
	}

protected:
	void ResolveTypes() override {
		types = children[0]->types;
	}
};

class LogicalCopyOnWriteRowCount : public LogicalCopyOnWritePassthrough {
public:
	using LogicalCopyOnWritePassthrough::LogicalCopyOnWritePassthrough;
	optional_ptr<IcebergCopyOnWriteRowCounter> counter;

	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &result = planner.Make<IcebergCopyOnWriteRowCounter>(child);
		counter = result.Cast<IcebergCopyOnWriteRowCounter>();
		return result;
	}

	string GetExtensionName() const override {
		return "iceberg_copy_on_write_row_count";
	}
};

class LogicalCopyOnWriteTouchedFiles : public LogicalCopyOnWritePassthrough {
public:
	LogicalCopyOnWriteTouchedFiles(unique_ptr<LogicalOperator> child, LogicalGet &keep_get)
	    : LogicalCopyOnWritePassthrough(std::move(child)), filename_column(keep_get.GetColumnIds().size() - 2) {
		// BindKeepScan appended filename and file_row_number to the scan's requested columns.
		if (!keep_get.dynamic_filters) {
			keep_get.dynamic_filters = make_shared_ptr<DynamicTableFilterSet>();
		}
		filters = keep_get.dynamic_filters;
	}

	optional_ptr<IcebergCopyOnWriteTouchedFiles> touched_files;

	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &result = planner.Make<IcebergCopyOnWriteTouchedFiles>(child, filters, filename_column);
		touched_files = result.Cast<IcebergCopyOnWriteTouchedFiles>();
		return result;
	}

	string GetExtensionName() const override {
		return "iceberg_copy_on_write_touched_files";
	}

private:
	ProjectionIndex filename_column;
	shared_ptr<DynamicTableFilterSet> filters;
};

//! Bind `SELECT * FROM <table>`, then add virtual columns to its scan: on V3, the row lineage columns
//! `_row_id` and `_last_updated_sequence_number`, then always `filename` and `file_row_number`. They are added by
//! column id, not by name, so a table column that happens to be called `filename` cannot shadow them.
unique_ptr<LogicalOperator> BindKeepScan(Binder &binder, IcebergTableSchemaVersion &table, bool with_row_lineage) {
	auto select = make_uniq<SelectNode>();
	select->select_list.push_back(make_uniq<StarExpression>());
	auto table_ref = make_uniq<BaseTableRef>();
	table_ref->SetQualifiedName(table.ParentCatalog().GetName(), table.ParentSchema().name, table.name);
	select->from_table = std::move(table_ref);

	auto bound = binder.Bind(*select);
	auto plan = std::move(bound.plan);
	if (plan->type != LogicalOperatorType::LOGICAL_PROJECTION || plan->children.size() != 1 ||
	    plan->children[0]->type != LogicalOperatorType::LOGICAL_GET) {
		throw InternalException("Copy-on-write: expected the table scan to bind as a projection over a scan");
	}
	auto &projection = plan->Cast<LogicalProjection>();
	auto &get = plan->children[0]->Cast<LogicalGet>();
	vector<column_t> virtual_columns;
	if (with_row_lineage) {
		virtual_columns.push_back(COLUMN_IDENTIFIER_ROW_ID);
		virtual_columns.push_back(IcebergMultiFileReader::COLUMN_IDENTIFIER_LAST_SEQUENCE_NUMBER);
	}
	virtual_columns.push_back(MultiFileReader::COLUMN_IDENTIFIER_FILENAME);
	virtual_columns.push_back(MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER);
	for (auto virtual_column : virtual_columns) {
		auto entry = get.virtual_columns.find(virtual_column);
		if (entry == get.virtual_columns.end()) {
			throw InternalException("Copy-on-write: the Iceberg scan does not expose virtual column %d",
			                        static_cast<int64_t>(virtual_column));
		}
		auto &column_ids = get.GetMutableColumnIds();
		column_ids.emplace_back(virtual_column);
		ColumnBinding binding(get.table_index, ProjectionIndex(column_ids.size() - 1));
		projection.expressions.push_back(
		    make_uniq<BoundColumnRefExpression>(entry->second.name, entry->second.type, binding));
	}
	if (with_row_lineage) {
		//! This scan is bound after IcebergPlannerRoutine runs, so do what it does for a scan of the lineage columns:
		//! server scan plans carry no data sequence numbers, so inherited ones need manifest-based planning.
		auto &scan_planner =
		    get.bind_data->Cast<MultiFileBindData>().file_list->Cast<IcebergMultiFileList>().GetScanPlanner();
		scan_planner.RequireRowIds();
		scan_planner.DisableServerSidePlanning();
	}
	return plan;
}

//! The statement's physical plan can already contain materialized or recursive CTEs. Their working tables
//! are registered in the same planner that will plan the two CTEs added by the rewrite.
TableIndex NewCTEIndex(Binder &binder, PhysicalPlanGenerator &planner) {
	auto index = binder.GenerateTableIndex();
	while (planner.recursive_cte_tables.count(index)) {
		index = binder.GenerateTableIndex();
	}
	return index;
}

unique_ptr<Expression> ColumnRef(const LogicalType &type, TableIndex table_index, idx_t column_index) {
	return make_uniq<BoundColumnRefExpression>(type, ColumnBinding(table_index, ProjectionIndex(column_index)));
}

class LogicalCopyOnWriteLineageCheck : public LogicalCopyOnWritePassthrough {
public:
	LogicalCopyOnWriteLineageCheck(unique_ptr<LogicalOperator> child, string statement)
	    : LogicalCopyOnWritePassthrough(std::move(child)), statement(std::move(statement)) {
	}

	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		return planner.Make<IcebergCopyOnWriteLineageCheck>(child, statement);
	}

	string GetExtensionName() const override {
		return "iceberg_copy_on_write_lineage_check";
	}

private:
	string statement;
};

PhysicalOperator &PlanJoinRewrite(ClientContext &context, PhysicalPlanGenerator &planner,
                                  IcebergTableSchemaVersion &table, PhysicalOperator &source,
                                  vector<unique_ptr<Expression>> raw_columns,
                                  optional_ptr<IcebergCopyOnWriteMergePositions> merge_positions = nullptr);

} // namespace

PhysicalOperator &IcebergCopyOnWrite::PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner,
                                                 LogicalDelete &op, IcebergTableSchemaVersion &table) {
	//! The DELETE's own scan emits the filename and file_row_number of every matching row
	vector<unique_ptr<Expression>> raw_columns;
	for (idx_t i = 0; i < 2; i++) {
		raw_columns.push_back(op.expressions[i]->Copy());
	}
	return PlanJoinRewrite(context, planner, table, planner.CreatePlan(*op.children[0]), std::move(raw_columns));
}

PhysicalOperator &IcebergCopyOnWrite::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner,
                                                 LogicalUpdate &op, IcebergTableSchemaVersion &table) {
	//! An Iceberg UPDATE is bound as a delete and an insert, so its expressions give the new value of every table
	//! column, followed in the scan's output by filename and file_row_number and, on V3, _row_id (see
	//! IcebergTableSchemaVersion::GetRowIdColumns).
	auto &match_plan = planner.CreatePlan(*op.children[0]);
	const bool with_row_lineage = table.table_info.GetMetadata().iceberg_version >= 3;
	auto match_column_count = match_plan.GetTypes().size();
	const idx_t lineage_column_count = with_row_lineage ? 1 : 0;
	if (match_column_count < 2 + lineage_column_count) {
		throw InternalException(
		    "Copy-on-write UPDATE: the scan has %llu columns, expected the row id columns at the end",
		    match_column_count);
	}
	vector<unique_ptr<Expression>> raw_columns;
	auto filename_index = match_column_count - lineage_column_count - 2;
	for (idx_t i = filename_index; i < filename_index + 2; i++) {
		raw_columns.push_back(make_uniq<BoundReferenceExpression>(match_plan.GetTypes()[i], i));
	}

	auto &columns = table.table_info.GetMetadata().GetLatestSchema().columns;
	if (op.columns.size() != columns.size()) {
		throw InternalException(
		    "Copy-on-write UPDATE: expected a new value for each of the %llu table columns, got %llu", columns.size(),
		    op.columns.size());
	}
	unordered_map<idx_t, idx_t> expression_index_by_column;
	for (idx_t i = 0; i < op.columns.size(); i++) {
		expression_index_by_column[op.columns[i].index] = i;
	}
	for (idx_t column = 0; column < op.columns.size(); column++) {
		auto expression_index = expression_index_by_column.at(column);
		auto expression = op.expressions[expression_index]->Copy();
		if (expression->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			expression = op.bound_defaults[expression_index]->Copy();
		}
		raw_columns.push_back(std::move(expression));
	}
	if (with_row_lineage) {
		//! SPEC: an updated row keeps its _row_id, and its _last_updated_sequence_number is written as NULL, so it
		//! inherits the sequence number of the snapshot that commits the update. A row inserted earlier in this
		//! transaction has no _row_id yet; it gets one at commit, as with a merge-on-read UPDATE.
		auto row_id_index = match_column_count - 1;
		raw_columns.push_back(make_uniq<BoundReferenceExpression>(match_plan.GetTypes()[row_id_index], row_id_index));
		raw_columns.push_back(make_uniq<BoundConstantExpression>(Value(LogicalType::BIGINT)));
	}
	return PlanJoinRewrite(context, planner, table, match_plan, std::move(raw_columns));
}

PhysicalOperator &IcebergCopyOnWrite::PlanMerge(ClientContext &context, PhysicalPlanGenerator &planner,
                                                IcebergTableSchemaVersion &table,
                                                IcebergCopyOnWriteMergePositions &positions) {
	return PlanJoinRewrite(context, planner, table, positions, {}, positions);
}

namespace {

PhysicalOperator &PlanJoinRewrite(ClientContext &context, PhysicalPlanGenerator &planner,
                                  IcebergTableSchemaVersion &table, PhysicalOperator &source,
                                  vector<unique_ptr<Expression>> raw_columns,
                                  optional_ptr<IcebergCopyOnWriteMergePositions> merge_positions) {
	auto &metadata = table.table_info.GetMetadata();
	//! A V3 rewrite carries each kept row's _row_id and _last_updated_sequence_number into the new files.
	//! Rows inserted in this transaction carry NULL until the commit assigns their lineage.
	const bool with_row_lineage = metadata.iceberg_version >= 3;
	const bool is_update = raw_columns.size() > 2;
	const string statement = merge_positions ? "MERGE" : is_update ? "UPDATE" : "DELETE";

	//! keep: the whole table again (on V3 followed by its row lineage columns), with its filename and file_row_number
	//! as the last two columns
	auto binder = Binder::CreateBinder(context);
	auto keep = BindKeepScan(*binder, table, with_row_lineage);
	auto &keep_get = keep->children[0]->Cast<LogicalGet>();
	auto &target_files = keep_get.bind_data->Cast<MultiFileBindData>().file_list->Cast<IcebergMultiFileList>();
	auto keep_index = keep->Cast<LogicalProjection>().table_index;
	auto column_count = keep->Cast<LogicalProjection>().expressions.size() - 2;
	vector<LogicalType> column_types;
	for (auto &expr : keep->Cast<LogicalProjection>().expressions) {
		column_types.push_back(expr->GetReturnType());
	}

	//! raw: the matched rows' filename and file_row_number, and for an UPDATE their new version, with the types of
	//! the rows the rewrite writes
	unique_ptr<LogicalOperator> matches = make_uniq<LogicalCopyOnWriteSource>(binder->GenerateTableIndex(), source);
	if (!merge_positions) {
		if (is_update && raw_columns.size() != 2 + column_count) {
			throw InternalException("Copy-on-write UPDATE: got %llu new values for the %llu written columns",
			                        raw_columns.size() - 2, column_count);
		}
		for (idx_t i = 2; i < raw_columns.size(); i++) {
			auto &value = raw_columns[i];
			auto &type = column_types[i - 2];
			if (value->GetReturnType() != type) {
				value = BoundCastExpression::AddCastToType(context, std::move(value), type);
			}
		}
		auto projection = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(raw_columns));
		projection->AddChild(std::move(matches));
		matches = std::move(projection);
	}
	matches->ResolveOperatorTypes();
	auto raw_types = matches->types;
	vector<Identifier> raw_names {"filename", "file_row_number"};
	for (idx_t i = 2; i < raw_types.size(); i++) {
		raw_names.emplace_back("value" + to_string(i - 2));
	}

	auto raw_index = NewCTEIndex(*binder, planner);
	auto dict_index = NewCTEIndex(*binder, planner);
	auto raw_ref = [&]() {
		return make_uniq<LogicalCTERef>(binder->GenerateTableIndex(), raw_index, raw_types, raw_names);
	};
	vector<LogicalType> dict_types {LogicalType::VARCHAR, LogicalType::BIGINT};
	auto dict_ref = [&]() {
		return make_uniq<LogicalCTERef>(binder->GenerateTableIndex(), dict_index, dict_types,
		                                vector<Identifier> {"filename", "file_no"});
	};

	//! dict: SELECT filename, row_number() OVER () AS file_no FROM (SELECT DISTINCT filename FROM raw), one row per
	//! touched file
	auto paths_ref = raw_ref();
	auto paths_ref_index = paths_ref->table_index;
	auto paths_index = binder->GenerateTableIndex();
	vector<unique_ptr<Expression>> paths_list;
	paths_list.push_back(ColumnRef(raw_types[0], paths_ref_index, 0));
	auto paths = make_uniq<LogicalProjection>(paths_index, std::move(paths_list));
	paths->AddChild(std::move(paths_ref));
	vector<unique_ptr<Expression>> distinct_targets;
	distinct_targets.push_back(ColumnRef(raw_types[0], paths_index, 0));
	auto distinct_paths = make_uniq<LogicalDistinct>(std::move(distinct_targets), DistinctType::DISTINCT);
	distinct_paths->AddChild(std::move(paths));
	auto window_index = binder->GenerateTableIndex();
	auto numbering = make_uniq<LogicalWindow>(window_index);
	auto row_number = GetBuiltinWindowFunction(context, RowNumberFun::Name, {})->Bind(context);
	row_number->WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
	row_number->WindowEndMutable() = WindowBoundary::CURRENT_ROW_ROWS;
	numbering->expressions.push_back(std::move(row_number));
	numbering->AddChild(std::move(distinct_paths));
	vector<unique_ptr<Expression>> dict_list;
	dict_list.push_back(ColumnRef(raw_types[0], paths_index, 0));
	dict_list.push_back(ColumnRef(dict_types[1], window_index, 0));
	unique_ptr<LogicalOperator> dict = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(dict_list));
	dict->AddChild(std::move(numbering));

	//! deletee: SELECT dict.file_no, raw.file_row_number FROM raw JOIN dict USING (filename). dict, one row per
	//! file, is the build side.
	auto deletee_raw = raw_ref();
	auto deletee_raw_index = deletee_raw->table_index;
	auto deletee_dict = dict_ref();
	auto deletee_dict_index = deletee_dict->table_index;
	auto numbering_join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	numbering_join->conditions.emplace_back(ColumnRef(raw_types[0], deletee_raw_index, 0),
	                                        ColumnRef(dict_types[0], deletee_dict_index, 0),
	                                        ExpressionType::COMPARE_EQUAL);
	numbering_join->AddChild(std::move(deletee_raw));
	numbering_join->AddChild(std::move(deletee_dict));
	auto deletee_index = binder->GenerateTableIndex();
	vector<unique_ptr<Expression>> deletee_list;
	deletee_list.push_back(ColumnRef(dict_types[1], deletee_dict_index, 1));
	deletee_list.push_back(ColumnRef(raw_types[1], deletee_raw_index, 1));
	auto deletee = make_uniq<LogicalProjection>(deletee_index, std::move(deletee_list));
	deletee->AddChild(std::move(numbering_join));

	//! keep JOIN dict ON keep.filename = dict.filename: dict has each file once, so this only adds the file number to
	//! the rows of the touched files
	auto touched = dict_ref();
	auto touched_index = touched->table_index;
	auto touched_join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	touched_join->conditions.emplace_back(ColumnRef(raw_types[0], keep_index, column_count),
	                                      ColumnRef(dict_types[0], touched_index, 0), ExpressionType::COMPARE_EQUAL);
	touched_join->AddChild(std::move(keep));
	// Publish an exact filename filter from the distinct dictionary rows before the keep scan starts.
	// DuckDB's general join filters can admit unrelated files above dynamic_or_filter_threshold.
	auto file_filter = make_uniq<LogicalCopyOnWriteTouchedFiles>(std::move(touched), keep_get);
	auto &file_filter_ref = *file_filter;
	touched_join->AddChild(std::move(file_filter));

	//! ANTI JOIN deletee ON dict.file_no = deletee.file_no AND keep.file_row_number = deletee.file_row_number
	auto anti_join = make_uniq<LogicalComparisonJoin>(JoinType::ANTI);
	anti_join->conditions.emplace_back(ColumnRef(dict_types[1], touched_index, 1),
	                                   ColumnRef(dict_types[1], deletee_index, 0), ExpressionType::COMPARE_EQUAL);
	anti_join->conditions.emplace_back(ColumnRef(raw_types[1], keep_index, column_count + 1),
	                                   ColumnRef(raw_types[1], deletee_index, 1), ExpressionType::COMPARE_EQUAL);
	//! Count the live rows of the touched files before the anti join removes the matched positions.
	auto touched_rows = make_uniq<LogicalCopyOnWriteRowCount>(std::move(touched_join));
	auto &touched_rows_ref = *touched_rows;
	anti_join->AddChild(std::move(touched_rows));
	anti_join->AddChild(std::move(deletee));

	//! SELECT keep.*
	vector<unique_ptr<Expression>> keep_list;
	for (idx_t i = 0; i < column_count; i++) {
		keep_list.push_back(ColumnRef(column_types[i], keep_index, i));
	}
	unique_ptr<LogicalOperator> rows = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(keep_list));
	rows->AddChild(std::move(anti_join));
	//! An earlier V3 snapshot in this transaction will assign any lineage that still reads NULL. Only the kept rows
	//! must have theirs: an updated row's sequence number is NULL on purpose.
	auto &transaction_data = table.table_info.transaction_data;
	if (with_row_lineage && transaction_data && transaction_data->has_pending_v3_snapshot) {
		rows = make_uniq<LogicalCopyOnWriteLineageCheck>(std::move(rows), statement);
	}

	//! For an UPDATE: UNION ALL SELECT <new values> FROM raw, counted
	optional_ptr<LogicalCopyOnWriteRowCount> updated_rows_ref;
	if (is_update) {
		auto updated_raw = raw_ref();
		auto updated_raw_index = updated_raw->table_index;
		vector<unique_ptr<Expression>> updated_list;
		for (idx_t i = 0; i < column_count; i++) {
			updated_list.push_back(ColumnRef(raw_types[2 + i], updated_raw_index, 2 + i));
		}
		auto updated = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(updated_list));
		updated->AddChild(std::move(updated_raw));
		auto updated_rows = make_uniq<LogicalCopyOnWriteRowCount>(std::move(updated));
		updated_rows_ref = updated_rows.get();
		rows = make_uniq<LogicalSetOperation>(binder->GenerateTableIndex(), column_count, std::move(rows),
		                                      std::move(updated_rows), LogicalOperatorType::LOGICAL_UNION, true);
	}

	//! The statement's plan is resolved already; only the new operators above the raw CTE body need it.
	ColumnBindingResolver dict_resolver;
	dict_resolver.VisitOperator(*dict);
	ColumnBindingResolver rows_resolver;
	rows_resolver.VisitOperator(*rows);

	auto with_dict = make_uniq<LogicalMaterializedCTE>("dict", dict_index, 2, std::move(dict), std::move(rows),
	                                                   CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	unique_ptr<LogicalOperator> plan =
	    make_uniq<LogicalMaterializedCTE>("raw", raw_index, raw_types.size(), std::move(matches), std::move(with_dict),
	                                      CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	plan->ResolveOperatorTypes();
	auto &rows_plan = planner.CreatePlan(*plan);
	if (rows_plan.GetTypes().size() != column_count) {
		throw InternalException("Copy-on-write %s: the planned rows have %llu columns, expected %llu", statement,
		                        rows_plan.GetTypes().size(), column_count);
	}
	if (!file_filter_ref.touched_files || !touched_rows_ref.counter ||
	    (updated_rows_ref && !updated_rows_ref->counter)) {
		throw InternalException("Copy-on-write %s: the rewrite inputs were not planned", statement);
	}

	//! Use the same replacement-file writer and snapshot staging as maintenance rewrites.
	auto &rewrite = planner
	                    .Make<IcebergCopyOnWriteRewrite>(
	                        table.table_info, *file_filter_ref.touched_files, *touched_rows_ref.counter,
	                        updated_rows_ref ? updated_rows_ref->counter : nullptr, merge_positions, target_files)
	                    .Cast<IcebergCopyOnWriteRewrite>();
	rewrite.PlanCopy(context, planner, metadata, rows_plan, optional_idx(),
	                 with_row_lineage ? IcebergInsertVirtualColumns::WRITE_ROW_ID_AND_SEQUENCE_NUMBER
	                                  : IcebergInsertVirtualColumns::NONE);
	return rewrite;
}

} // namespace

} // namespace duckdb
