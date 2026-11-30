#include "execution/operator/copy_on_write/iceberg_copy_on_write_operators.hpp"

#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "catalog/rest/catalog_entry/table/iceberg_table.hpp"
#include "catalog/rest/transaction/iceberg_transaction_data.hpp"
#include "core/deletes/iceberg_delete_data.hpp"
#include "planning/iceberg_multi_file_list.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Row counter
//===--------------------------------------------------------------------===//
namespace {

class RowCounterGlobalState : public GlobalOperatorState {
public:
	atomic<idx_t> count {0};
};

struct TouchedFileState : public GlobalOperatorState {
	mutex lock;
	vector<Value> files;
};

} // namespace

IcebergCopyOnWriteRowCounter::IcebergCopyOnWriteRowCounter(PhysicalPlan &physical_plan, PhysicalOperator &child)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, child.GetTypes(), child.estimated_cardinality) {
	children.push_back(child);
}

unique_ptr<GlobalOperatorState> IcebergCopyOnWriteRowCounter::GetGlobalOperatorState(ClientContext &context) const {
	return make_uniq<RowCounterGlobalState>();
}

OperatorResultType IcebergCopyOnWriteRowCounter::Execute(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                         GlobalOperatorState &gstate_p, OperatorState &state_p) const {
	auto &gstate = gstate_p.Cast<RowCounterGlobalState>();
	gstate.count += input.size();
	chunk.Reference(input);
	return OperatorResultType::NEED_MORE_INPUT;
}

idx_t IcebergCopyOnWriteRowCounter::GetCount() const {
	if (!op_state) {
		throw InternalException("Copy-on-write: the rows were read before they were counted");
	}
	return op_state->Cast<RowCounterGlobalState>().count.load();
}

string IcebergCopyOnWriteRowCounter::GetName() const {
	return "ICEBERG_COPY_ON_WRITE_ROW_COUNT";
}

//===--------------------------------------------------------------------===//
// Touched files
//===--------------------------------------------------------------------===//
IcebergCopyOnWriteTouchedFiles::IcebergCopyOnWriteTouchedFiles(PhysicalPlan &physical_plan, PhysicalOperator &child,
                                                               shared_ptr<DynamicTableFilterSet> filters,
                                                               ProjectionIndex filename_column)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, child.GetTypes(), child.estimated_cardinality),
      filters(std::move(filters)), filename_column(filename_column) {
	children.push_back(child);
}

unique_ptr<GlobalOperatorState> IcebergCopyOnWriteTouchedFiles::GetGlobalOperatorState(ClientContext &context) const {
	return make_uniq<TouchedFileState>();
}

OperatorResultType IcebergCopyOnWriteTouchedFiles::Execute(ExecutionContext &context, DataChunk &input,
                                                           DataChunk &chunk, GlobalOperatorState &gstate,
                                                           OperatorState &state) const {
	auto &file_state = gstate.Cast<TouchedFileState>();
	lock_guard<mutex> guard(file_state.lock);
	for (idx_t i = 0; i < input.size(); i++) {
		auto file = input.GetValue(0, i);
		if (file.IsNull()) {
			throw InternalException("Copy-on-write: a touched file must have a filename");
		}
		file_state.files.push_back(std::move(file));
	}
	chunk.Reference(input);
	return OperatorResultType::NEED_MORE_INPUT;
}

OperatorFinalResultType IcebergCopyOnWriteTouchedFiles::OperatorFinalize(Pipeline &pipeline, Event &event,
                                                                         ClientContext &context,
                                                                         OperatorFinalizeInput &input) const {
	filters->ClearFilters(*this);
	auto &files = input.global_state.Cast<TouchedFileState>().files;
	if (!files.empty()) {
		auto column = make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, idx_t(0));
		auto filter = ExpressionFilter::CreateInExpression(std::move(column), files);
		filters->PushFilter(*this, filename_column, make_uniq<ExpressionFilter>(std::move(filter)));
	}
	return OperatorFinalResultType::FINISHED;
}

const vector<Value> &IcebergCopyOnWriteTouchedFiles::GetFiles() const {
	return op_state->Cast<TouchedFileState>().files;
}

string IcebergCopyOnWriteTouchedFiles::GetName() const {
	return "ICEBERG_COPY_ON_WRITE_TOUCHED_FILES";
}

//===--------------------------------------------------------------------===//
// Lineage check
//===--------------------------------------------------------------------===//
IcebergCopyOnWriteLineageCheck::IcebergCopyOnWriteLineageCheck(PhysicalPlan &physical_plan, PhysicalOperator &child,
                                                               string statement)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, child.GetTypes(), child.estimated_cardinality),
      statement(std::move(statement)) {
	if (types.size() < 2) {
		throw InternalException("Copy-on-write %s: the kept rows do not end with the row lineage columns",
		                        this->statement);
	}
	children.push_back(child);
}

OperatorResultType IcebergCopyOnWriteLineageCheck::Execute(ExecutionContext &context, DataChunk &input,
                                                           DataChunk &chunk, GlobalOperatorState &gstate,
                                                           OperatorState &state) const {
	//! The kept rows end with _row_id and _last_updated_sequence_number
	auto column_count = input.ColumnCount();
	if (input.size() && (VectorOperations::HasNull(input.data[column_count - 2]) ||
	                     VectorOperations::HasNull(input.data[column_count - 1]))) {
		throw InvalidInputException("Copy-on-write %s cannot preserve uncommitted row lineage. "
		                            "Commit the earlier changes to this table before running the %s.",
		                            statement, statement);
	}
	chunk.Reference(input);
	return OperatorResultType::NEED_MORE_INPUT;
}

string IcebergCopyOnWriteLineageCheck::GetName() const {
	return "ICEBERG_COPY_ON_WRITE_LINEAGE_CHECK";
}

//===--------------------------------------------------------------------===//
// MERGE positions
//===--------------------------------------------------------------------===//
namespace {
struct MergePositionsGlobalState : public GlobalSinkState {
	MergePositionsGlobalState(ClientContext &context, const vector<LogicalType> &types) : positions(context, types) {
	}

	mutex lock;
	ColumnDataCollection positions;
	ColumnDataScanState scan;
	idx_t merged_count = 0;
};
} // namespace

IcebergCopyOnWriteMergePositions::IcebergCopyOnWriteMergePositions(PhysicalPlan &physical_plan,
                                                                   PhysicalOperator &merge_plan)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, {LogicalType::VARCHAR, LogicalType::BIGINT},
                       merge_plan.estimated_cardinality) {
	children.push_back(merge_plan);
}

void IcebergCopyOnWriteMergePositions::BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) {
	PhysicalOperator::BuildPipelines(current, meta_pipeline);
	// The child MERGE's action pipelines append positions before the MERGE emits its count to this sink.
	sink_state = GetGlobalSinkState(current.GetClientContext());
}

unique_ptr<GlobalSinkState> IcebergCopyOnWriteMergePositions::GetGlobalSinkState(ClientContext &context) const {
	return make_uniq<MergePositionsGlobalState>(context, types);
}

void IcebergCopyOnWriteMergePositions::Append(DataChunk &chunk, const vector<idx_t> &row_id_indexes) const {
	DataChunk positions;
	positions.InitializeEmpty(types);
	positions.ReferenceColumns(chunk, row_id_indexes);
	if (VectorOperations::HasNull(positions.data[0]) || VectorOperations::HasNull(positions.data[1])) {
		throw InternalException("Copy-on-write MERGE: a removed row must have a filename and file_row_number");
	}
	auto &state = sink_state->Cast<MergePositionsGlobalState>();
	lock_guard<mutex> guard(state.lock);
	state.positions.Append(positions);
}

idx_t IcebergCopyOnWriteMergePositions::GetMergedCount() const {
	return sink_state->Cast<MergePositionsGlobalState>().merged_count;
}

idx_t IcebergCopyOnWriteMergePositions::GetRemovedCount() const {
	return sink_state->Cast<MergePositionsGlobalState>().positions.Count();
}

SinkResultType IcebergCopyOnWriteMergePositions::Sink(ExecutionContext &context, DataChunk &chunk,
                                                      OperatorSinkInput &input) const {
	auto &state = input.global_state.Cast<MergePositionsGlobalState>();
	for (idx_t i = 0; i < chunk.size(); i++) {
		state.merged_count += NumericCast<idx_t>(chunk.GetValue(0, i).GetValue<int64_t>());
	}
	return SinkResultType::NEED_MORE_INPUT;
}

SinkFinalizeType IcebergCopyOnWriteMergePositions::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                                            OperatorSinkFinalizeInput &input) const {
	auto &state = input.global_state.Cast<MergePositionsGlobalState>();
	state.positions.InitializeScan(state.scan);
	return SinkFinalizeType::READY;
}

SourceResultType IcebergCopyOnWriteMergePositions::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                                   OperatorSourceInput &input) const {
	auto &state = sink_state->Cast<MergePositionsGlobalState>();
	return state.positions.Scan(state.scan, chunk) ? SourceResultType::HAVE_MORE_OUTPUT : SourceResultType::FINISHED;
}

string IcebergCopyOnWriteMergePositions::GetName() const {
	return "ICEBERG_COPY_ON_WRITE_MERGE_POSITIONS";
}

//===--------------------------------------------------------------------===//
// Rewrite
//===--------------------------------------------------------------------===//
namespace {

//! SPEC: when removing a data file, writers must also remove any deletion vector that applies to it. Like a
//! merge-on-read DELETE replacing a vector, this also removes the file-scoped position delete files; partition-scoped
//! ones may still apply to other data files and stay.
void AddReplacedFile(IcebergFileRewriteInput &result, const string &file, const IcebergMultiFileList &target_files) {
	result.replaced_files.emplace_back(file);
	auto existing_deletes = target_files.GetExistingPositionalDeleteData(file);
	if (existing_deletes) {
		for (auto &delete_file : existing_deletes->source_files) {
			result.replaced_files.push_back(delete_file);
		}
	}
}

} // namespace

IcebergCopyOnWriteRewrite::IcebergCopyOnWriteRewrite(PhysicalPlan &physical_plan, IcebergTable &table,
                                                     IcebergCopyOnWriteTouchedFiles &touched_files,
                                                     IcebergCopyOnWriteRowCounter &touched_rows,
                                                     optional_ptr<IcebergCopyOnWriteRowCounter> updated_rows,
                                                     optional_ptr<IcebergCopyOnWriteMergePositions> merge_positions,
                                                     const IcebergMultiFileList &target_files)
    : IcebergFileRewrite(physical_plan, {LogicalType::BIGINT}, 1, IcebergWriteOperation::COPY_ON_WRITE_DELETE),
      table(table), touched_files(touched_files), touched_rows(touched_rows), updated_rows(updated_rows),
      merge_positions(merge_positions), target_files(target_files) {
}

unique_ptr<GlobalSinkState> IcebergCopyOnWriteRewrite::GetGlobalSinkState(ClientContext &context) const {
	return make_uniq<IcebergFileRewriteGlobalState>(context, table);
}

SourceResultType IcebergCopyOnWriteRewrite::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                            OperatorSourceInput &input) const {
	auto &state = sink_state->Cast<IcebergFileRewriteGlobalState>();
	//! An UPDATE returns the rows it updated, a DELETE the rows it removed, a MERGE what the MERGE reported
	auto count = merge_positions ? merge_positions->GetMergedCount()
	             : updated_rows  ? updated_rows->GetCount()
	                             : GetDeletedCount(state.insert_count.load());
	chunk.data[0].Append(Value::BIGINT(NumericCast<int64_t>(count)));
	chunk.SetChildCardinality(1);
	return SourceResultType::FINISHED;
}

IcebergFileRewriteInput IcebergCopyOnWriteRewrite::GetRewriteInput(const IcebergFileRewriteGlobalState &state) const {
	//! Replacement rows come from this scan, so retain OVERWRITE's non-retryable policy.
	//! Without replacement files, DELETE only invalidates stable paths. Its manifest identities
	//! are rebuilt for each commit attempt, including those of files inserted in this transaction.
	IcebergFileRewriteInput result(state.added_data_files ? IcebergSnapshotOperationType::OVERWRITE
	                                                      : IcebergSnapshotOperationType::DELETE);
	//! Every live row of a touched file is written once, kept or updated, unless an UPDATE ... FROM matched a row
	//! more than once: then that row is written once per match.
	if (updated_rows && state.insert_count.load() != touched_rows.GetCount()) {
		throw NotImplementedException(
		    "The same row was updated multiple times - this is not (yet) supported in Iceberg. Eliminate "
		    "duplicate matches prior to running the UPDATE");
	}
	//! A MERGE writes its new rows itself, so this rewrite writes only the kept rows: touched - kept is the number
	//! of distinct positions removed. More positions than that means its actions matched a row more than once.
	if (merge_positions && merge_positions->GetRemovedCount() != GetDeletedCount(state.insert_count.load())) {
		throw NotImplementedException(
		    "The same row was updated multiple times - this is not (yet) supported in Iceberg. Eliminate "
		    "duplicate matches prior to running the MERGE");
	}
	for (auto &file : touched_files.GetFiles()) {
		AddReplacedFile(result, StringValue::Get(file), target_files);
	}
	return result;
}

void IcebergCopyOnWriteRewrite::StageRewrite(IcebergTransactionData &transaction_data,
                                             const IcebergFileRewriteGlobalState &state,
                                             IcebergSnapshotOperationType operation,
                                             vector<IcebergManifestEntry> &&new_entries,
                                             IcebergManifestDeletes &&replaced_files) const {
	if (!merge_positions) {
		IcebergFileRewrite::StageRewrite(transaction_data, state, operation, std::move(new_entries),
		                                 std::move(replaced_files));
		return;
	}
	//! A MERGE's rewrite joins the snapshot its actions stage
	if (operation == IcebergSnapshotOperationType::DELETE) {
		transaction_data.AddDeleteSnapshot(partitioned_manifest_entry_map_t(), std::move(replaced_files), true);
	} else {
		transaction_data.AddSnapshot(operation, std::move(new_entries), std::move(replaced_files), true);
	}
}

idx_t IcebergCopyOnWriteRewrite::GetDeletedCount(idx_t kept) const {
	auto touched = touched_rows.GetCount();
	if (kept > touched) {
		throw InternalException("Copy-on-write DELETE: kept %llu rows of the %llu rows of the touched files", kept,
		                        touched);
	}
	return touched - kept;
}

} // namespace duckdb
