//===----------------------------------------------------------------------===//
//                         DuckDB
//
// execution/operator/copy_on_write/iceberg_copy_on_write_operators.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "execution/operator/iceberg_file_rewrite.hpp"

namespace duckdb {

class IcebergMultiFileList;
struct IcebergTable;

//! Counts rows on either side of the rewrite while passing them through to the writer.
class IcebergCopyOnWriteRowCounter : public PhysicalOperator {
public:
	IcebergCopyOnWriteRowCounter(PhysicalPlan &physical_plan, PhysicalOperator &child);

	//! The number of rows that passed; valid once its pipeline has finished
	idx_t GetCount() const;

public:
	unique_ptr<GlobalOperatorState> GetGlobalOperatorState(ClientContext &context) const override;
	OperatorResultType Execute(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
	                           GlobalOperatorState &gstate, OperatorState &state) const override;

	bool ParallelOperator() const override {
		return true;
	}

	string GetName() const override;
};

//! Consumes one dictionary row per touched file on the build side of the join. Before its probe starts,
//! install the exact filename filter on the keep scan. The rewrite also uses these paths at commit.
class IcebergCopyOnWriteTouchedFiles : public PhysicalOperator {
public:
	IcebergCopyOnWriteTouchedFiles(PhysicalPlan &physical_plan, PhysicalOperator &child,
	                               shared_ptr<DynamicTableFilterSet> filters, ProjectionIndex filename_column);
	const vector<Value> &GetFiles() const;
	unique_ptr<GlobalOperatorState> GetGlobalOperatorState(ClientContext &context) const override;
	OperatorResultType Execute(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
	                           GlobalOperatorState &gstate, OperatorState &state) const override;
	bool ParallelOperator() const override {
		return true;
	}
	bool RequiresOperatorFinalize() const override {
		return true;
	}
	OperatorFinalResultType OperatorFinalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                                         OperatorFinalizeInput &input) const override;
	string GetName() const override;

private:
	shared_ptr<DynamicTableFilterSet> filters;
	ProjectionIndex filename_column;
};

//! Passes the kept rows of a V3 copy-on-write rewrite through, refusing any whose lineage is still NULL. Such a row
//! was inserted earlier in this transaction, and a NULL written here would inherit from the replacement file,
//! changing the identity or last update of an unchanged row between the two snapshots published at commit.
class IcebergCopyOnWriteLineageCheck : public PhysicalOperator {
public:
	IcebergCopyOnWriteLineageCheck(PhysicalPlan &physical_plan, PhysicalOperator &child, string statement);

	//! DELETE, UPDATE or MERGE, for the error
	string statement;

public:
	OperatorResultType Execute(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
	                           GlobalOperatorState &gstate, OperatorState &state) const override;

	bool ParallelOperator() const override {
		return true;
	}

	string GetName() const override;
};

//! Buffers the (filename, file_row_number) columns supplied by MERGE actions. Once the MERGE has finished, its
//! row count is available to the rewrite and the buffered positions are the input to the raw CTE.
class IcebergCopyOnWriteMergePositions : public PhysicalOperator {
public:
	IcebergCopyOnWriteMergePositions(PhysicalPlan &physical_plan, PhysicalOperator &merge_plan);

	void Append(DataChunk &chunk, const vector<idx_t> &row_id_indexes) const;
	idx_t GetMergedCount() const;
	idx_t GetRemovedCount() const;

public:
	void BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) override;
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;
	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override;

	bool IsSink() const override {
		return true;
	}

	// Source: the removed positions
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override;

	bool IsSource() const override {
		return true;
	}

	string GetName() const override;
};

//! Writes the rows of a copy-on-write DELETE, UPDATE or MERGE and replaces the touched files in one snapshot. Returns
//! the statement's row count: the rows a DELETE removed, the rows an UPDATE updated, or what a MERGE reported.
class IcebergCopyOnWriteRewrite : public IcebergFileRewrite {
public:
	IcebergCopyOnWriteRewrite(PhysicalPlan &physical_plan, IcebergTable &table,
	                          IcebergCopyOnWriteTouchedFiles &touched_files, IcebergCopyOnWriteRowCounter &touched_rows,
	                          optional_ptr<IcebergCopyOnWriteRowCounter> updated_rows,
	                          optional_ptr<IcebergCopyOnWriteMergePositions> merge_positions,
	                          const IcebergMultiFileList &target_files);

	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override;

protected:
	IcebergFileRewriteInput GetRewriteInput(const IcebergFileRewriteGlobalState &state) const override;
	void StageRewrite(IcebergTransactionData &transaction_data, const IcebergFileRewriteGlobalState &state,
	                  IcebergSnapshotOperationType operation, vector<IcebergManifestEntry> &&new_entries,
	                  IcebergManifestDeletes &&replaced_files) const override;

private:
	//! Every live row of a touched file is either deleted or kept. `deletee` may list a row twice, the probe side
	//! cannot, so this is the number of distinct deleted rows. The kept rows are the rows the writer wrote.
	idx_t GetDeletedCount(idx_t kept) const;

	IcebergTable &table;
	IcebergCopyOnWriteTouchedFiles &touched_files;
	//! The rows of the touched files, counted on the probe side of the join
	IcebergCopyOnWriteRowCounter &touched_rows;
	//! For an UPDATE: the updated rows, written after the kept ones
	optional_ptr<IcebergCopyOnWriteRowCounter> updated_rows;
	//! For a MERGE: its row count and the number of positions it removed
	optional_ptr<IcebergCopyOnWriteMergePositions> merge_positions;
	//! The file list of the keep scan, which reads every touched file. It has loaded their delete files, which are
	//! removed together with them. Not the DELETE's own scan: in a DELETE ... USING, the scan that a matched row's
	//! filename comes from can be the source's.
	const IcebergMultiFileList &target_files;
};

} // namespace duckdb
