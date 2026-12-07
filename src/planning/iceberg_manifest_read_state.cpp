#include "planning/iceberg_manifest_read_state.hpp"

#include "core/metadata/manifest/iceberg_manifest.hpp"

namespace duckdb {

void ManifestEntryReadState::PushBatch(idx_t manifest_index, const deque<IcebergManifestEntry> &entries,
                                       idx_t start_index) {
	ManifestReadBatch batch {manifest_index, {entries.begin() + start_index, entries.end()}};
	lock_guard<mutex> guard(lock);
	batches.push_back(std::move(batch));
}

bool ManifestEntryReadState::TryReadBatch(IcebergDataViewCursor &cursor) const {
	lock_guard<mutex> guard(lock);
	if (cursor.next_batch_idx >= batches.size()) {
		return false;
	}
	cursor.current_batch = batches[cursor.next_batch_idx++];
	cursor.current_batch_offset = 0;
	return true;
}

} // namespace duckdb
