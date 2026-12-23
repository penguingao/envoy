#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "envoy/stream_info/filter_state.h"

#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

// Request-scoped FilterState container caching pre-filter (pre-transform) upstream request
// payloads across retries.
//
// Attempt 1 ingests the request body up to end_stream (and parses JSON when applicable), then
// commits it here before running the AI filter pipeline (unlike `APMRequestPayloadIndex`, which
// `RequestFilterManager` publishes after the pipeline with the post-filter offset index):
// - A parsed JsonWithExtBuf (with its PayloadReader bound) for AI endpoints, or
// - A PayloadReader alone for passthrough payloads.
//
// Subsequent retry attempts check out a cloned JsonWithExtBuf sharing the underlying
// PayloadReader and skip IngestionBufferManager / JsonWithExtBufParser ingestion completely.
class IngestedRequestPayloadState : public StreamInfo::FilterState::Object {
public:
  static constexpr absl::string_view kFilterStateKey =
      "envoy.filters.http.ai_protocol_manager.ingested_request_payload";

  enum class CheckoutStatus {
    // No cached entry exists for (filter_config_name, stream_id).
    NotFound,
    // Another concurrent attempt is actively ingesting this request.
    IngestingElsewhere,
    // A committed payload is available in CheckoutResult::payload.
    Hit,
    // A prior attempt's external buffer failed or aborted mid-upload after receiving body bytes.
    PriorAttemptFailed,
    // The cached payload was already explicitly released after non-retriable response headers.
    Released,
  };

  struct CheckoutPayload {
    PayloadReaderSharedPtr reader;
    std::optional<JsonWithExtBuf> document;
  };

  struct CheckoutResult {
    CheckoutStatus status{CheckoutStatus::NotFound};
    std::optional<CheckoutPayload> payload;
  };

  IngestedRequestPayloadState() = default;

  // Returns the mutable state object stored on `filter_state`, creating one if absent.
  static IngestedRequestPayloadState& getOrCreate(StreamInfo::FilterState& filter_state);

  // Returns the mutable state object stored on `filter_state`, or nullptr if none exists.
  static IngestedRequestPayloadState* findMutable(StreamInfo::FilterState& filter_state);

  // Releases all cached entries on `filter_state` (no-op if no state object exists).
  static void releaseAllInFilterState(StreamInfo::FilterState& filter_state);

  // Clears all entries on `filter_state`, e.g. on downstream internal redirect.
  static void clearAllInFilterState(StreamInfo::FilterState& filter_state);

  // Checks out a cached payload for `(filter_config_name, stream_id)`.
  // Any stale entry left by an earlier stream_id (e.g. upstream internal redirect) is dropped.
  CheckoutResult checkout(absl::string_view filter_config_name, uint64_t stream_id);

  // Registers an active ingestion attempt when no active/committed/released entry exists.
  // Returns a non-zero ingest token owned by the caller, or std::nullopt if another concurrent
  // attempt is already ingesting (or has already committed/released).
  std::optional<uint64_t> tryBeginIngest(absl::string_view filter_config_name, uint64_t stream_id);

  // Ends an uncommitted ingestion attempt owned by `ingest_token`.
  // When `had_body_bytes` is true, marks the entry failed so a subsequent 0-byte retry fails closed
  // while still allowing a full offset-0 router replay to re-ingest; otherwise erases the entry.
  void abortIngest(absl::string_view filter_config_name, uint64_t stream_id, uint64_t ingest_token,
                   bool had_body_bytes);

  // Commits an ingested JSON request payload and its exported reader at end_stream, before AI
  // filters run.
  void commitParsed(absl::string_view filter_config_name, uint64_t stream_id,
                    const JsonWithExtBuf& doc, PayloadReaderSharedPtr reader);

  // Commits an unparsed passthrough request payload reader at end_stream.
  void commitPassthrough(absl::string_view filter_config_name, uint64_t stream_id,
                         PayloadReaderSharedPtr reader);

  // Invalidates a cached entry after an ExternalBuffer write or read error.
  void invalidate(absl::string_view filter_config_name, uint64_t stream_id);

  // True if the entry for `(filter_config_name, stream_id)` has been explicitly released.
  bool isReleased(absl::string_view filter_config_name, uint64_t stream_id) const;

  // Drops the cached document and reader for `(filter_config_name, stream_id)` and marks the entry
  // released once non-retriable response headers arrive.
  void release(absl::string_view filter_config_name, uint64_t stream_id);

  // Drops all cached documents and readers and marks existing entries released.
  void releaseAll();

  // Removes all entries completely.
  void clearAll();

private:
  enum class Phase {
    Ingesting,
    Committed,
    Failed,
    Released,
  };

  struct Entry {
    uint64_t stream_id{0};
    Phase phase{Phase::Ingesting};
    uint64_t ingest_token{0};
    PayloadReaderSharedPtr reader;
    std::optional<JsonWithExtBuf> document;
  };

  // Returns the entry to populate for a commit on `(filter_config_name, stream_id)`, dropping any
  // stale stream_id entry. Returns nullptr if the entry is already released or holds a healthy
  // committed reader.
  Entry* prepareCommitEntry(absl::string_view filter_config_name, uint64_t stream_id);

  uint64_t next_token_{0};
  absl::flat_hash_map<std::string, Entry> entries_;
};

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
