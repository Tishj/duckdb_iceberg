#pragma once

#include "duckdb.hpp"
#include "duckdb/common/deque.hpp"
#include "duckdb/common/mutex.hpp"

namespace duckdb {

struct IcebergManifestEntry;

//! Immutable after publication. Later appends to the manifest preserve these references.
struct ManifestReadBatch {
	idx_t manifest_list_entry_idx;
	vector<reference<const IcebergManifestEntry>> entries;
};

struct IcebergDataViewCursor {
	idx_t next_batch_idx = 0;
	optional_ptr<const ManifestReadBatch> current_batch;
	idx_t current_batch_offset = 0;
};

struct ManifestEntryReadState {
public:
	void PushBatch(idx_t manifest_index, const deque<IcebergManifestEntry> &entries, idx_t start_index = 0);
	bool TryReadBatch(IcebergDataViewCursor &cursor) const;

private:
	//! Lock guarding the batches against concurrent access
	mutable mutex lock;
	//! Each view can retain its current batch while more batches are published.
	deque<ManifestReadBatch> batches;
};

} // namespace duckdb
