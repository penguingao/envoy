#include "source/extensions/filters/http/ai_protocol_manager/ingested_request_payload_state.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "envoy/stream_info/filter_state.h"

#include "source/common/common/assert.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

IngestedRequestPayloadState&
IngestedRequestPayloadState::getOrCreate(StreamInfo::FilterState& filter_state) {
  if (IngestedRequestPayloadState* existing = findMutable(filter_state); existing != nullptr) {
    return *existing;
  }
  auto state = std::make_shared<IngestedRequestPayloadState>();
  IngestedRequestPayloadState* raw = state.get();
  filter_state.setData(kFilterStateKey, std::move(state),
                       StreamInfo::FilterState::LifeSpan::Request);
  return *raw;
}

IngestedRequestPayloadState*
IngestedRequestPayloadState::findMutable(StreamInfo::FilterState& filter_state) {
  return filter_state.getDataMutable<IngestedRequestPayloadState>(kFilterStateKey);
}

void IngestedRequestPayloadState::releaseAllInFilterState(StreamInfo::FilterState& filter_state) {
  if (IngestedRequestPayloadState* existing = findMutable(filter_state); existing != nullptr) {
    existing->releaseAll();
  }
}

void IngestedRequestPayloadState::clearAllInFilterState(StreamInfo::FilterState& filter_state) {
  if (IngestedRequestPayloadState* existing = findMutable(filter_state); existing != nullptr) {
    existing->clearAll();
  }
}

IngestedRequestPayloadState::CheckoutResult
IngestedRequestPayloadState::checkout(absl::string_view filter_config_name, uint64_t stream_id) {
  auto it = entries_.find(filter_config_name);
  if (it == entries_.end()) {
    return {CheckoutStatus::NotFound, std::nullopt};
  }
  if (it->second.stream_id != stream_id) {
    entries_.erase(it);
    return {CheckoutStatus::NotFound, std::nullopt};
  }

  Entry& entry = it->second;
  switch (entry.phase) {
  case Phase::Ingesting:
    return {CheckoutStatus::IngestingElsewhere, std::nullopt};
  case Phase::Committed: {
    if (entry.reader == nullptr || entry.reader->hasFailed()) {
      entry.phase = Phase::Failed;
      entry.ingest_token = 0;
      entry.document.reset();
      entry.reader.reset();
      return {CheckoutStatus::PriorAttemptFailed, std::nullopt};
    }
    CheckoutPayload out;
    out.reader = entry.reader;
    if (entry.document.has_value()) {
      out.document.emplace(entry.document->clone());
    }
    return {CheckoutStatus::Hit, std::move(out)};
  }
  case Phase::Failed:
    return {CheckoutStatus::PriorAttemptFailed, std::nullopt};
  case Phase::Released:
    return {CheckoutStatus::Released, std::nullopt};
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

std::optional<uint64_t>
IngestedRequestPayloadState::tryBeginIngest(absl::string_view filter_config_name,
                                            uint64_t stream_id) {
  auto it = entries_.find(filter_config_name);
  if (it != entries_.end() && it->second.stream_id != stream_id) {
    entries_.erase(it);
    it = entries_.end();
  }
  if (it != entries_.end()) {
    if (it->second.phase != Phase::Failed) {
      return std::nullopt;
    }
    const uint64_t token = ++next_token_;
    it->second.phase = Phase::Ingesting;
    it->second.ingest_token = token;
    it->second.reader.reset();
    it->second.document.reset();
    return token;
  }

  const uint64_t token = ++next_token_;
  Entry entry;
  entry.stream_id = stream_id;
  entry.phase = Phase::Ingesting;
  entry.ingest_token = token;
  entries_.emplace(std::string(filter_config_name), std::move(entry));
  return token;
}

void IngestedRequestPayloadState::abortIngest(absl::string_view filter_config_name,
                                              uint64_t stream_id, uint64_t ingest_token,
                                              bool had_body_bytes) {
  if (ingest_token == 0) {
    return;
  }
  auto it = entries_.find(filter_config_name);
  if (it == entries_.end() || it->second.stream_id != stream_id ||
      it->second.phase != Phase::Ingesting || it->second.ingest_token != ingest_token) {
    return;
  }
  if (had_body_bytes) {
    it->second.phase = Phase::Failed;
    it->second.ingest_token = 0;
    it->second.reader.reset();
    it->second.document.reset();
  } else {
    entries_.erase(it);
  }
}

IngestedRequestPayloadState::Entry*
IngestedRequestPayloadState::prepareCommitEntry(absl::string_view filter_config_name,
                                                uint64_t stream_id) {
  auto it = entries_.find(filter_config_name);
  if (it != entries_.end() && it->second.stream_id != stream_id) {
    entries_.erase(it);
    it = entries_.end();
  }
  if (it != entries_.end()) {
    if (it->second.phase == Phase::Released) {
      return nullptr;
    }
    if (it->second.phase == Phase::Committed && it->second.reader != nullptr &&
        !it->second.reader->hasFailed()) {
      return nullptr;
    }
  }

  Entry& entry = (it != entries_.end())
                     ? it->second
                     : entries_.emplace(std::string(filter_config_name), Entry{}).first->second;
  entry.stream_id = stream_id;
  entry.ingest_token = 0;
  return &entry;
}

void IngestedRequestPayloadState::commitParsed(absl::string_view filter_config_name,
                                               uint64_t stream_id, const JsonWithExtBuf& doc,
                                               PayloadReaderSharedPtr reader) {
  Entry* entry = prepareCommitEntry(filter_config_name, stream_id);
  if (entry == nullptr) {
    return;
  }
  if (reader == nullptr || reader->hasFailed()) {
    entry->phase = Phase::Failed;
    entry->document.reset();
    entry->reader.reset();
    return;
  }

  JsonWithExtBuf cloned = doc.clone();
  cloned.setPayloadReader(reader);
  entry->phase = Phase::Committed;
  entry->reader = std::move(reader);
  entry->document.emplace(std::move(cloned));
}

void IngestedRequestPayloadState::commitPassthrough(absl::string_view filter_config_name,
                                                    uint64_t stream_id,
                                                    PayloadReaderSharedPtr reader) {
  Entry* entry = prepareCommitEntry(filter_config_name, stream_id);
  if (entry == nullptr) {
    return;
  }
  entry->document.reset();
  if (reader == nullptr || reader->hasFailed()) {
    entry->phase = Phase::Failed;
    entry->reader.reset();
    return;
  }

  entry->phase = Phase::Committed;
  entry->reader = std::move(reader);
}

void IngestedRequestPayloadState::invalidate(absl::string_view filter_config_name,
                                             uint64_t stream_id) {
  auto it = entries_.find(filter_config_name);
  if (it == entries_.end() || it->second.stream_id != stream_id ||
      it->second.phase == Phase::Released) {
    return;
  }
  it->second.phase = Phase::Failed;
  it->second.ingest_token = 0;
  it->second.document.reset();
  it->second.reader.reset();
}

bool IngestedRequestPayloadState::isReleased(absl::string_view filter_config_name,
                                             uint64_t stream_id) const {
  auto it = entries_.find(filter_config_name);
  return it != entries_.end() && it->second.stream_id == stream_id &&
         it->second.phase == Phase::Released;
}

void IngestedRequestPayloadState::release(absl::string_view filter_config_name,
                                          uint64_t stream_id) {
  auto it = entries_.find(filter_config_name);
  if (it == entries_.end() || it->second.stream_id != stream_id) {
    return;
  }
  it->second.phase = Phase::Released;
  it->second.ingest_token = 0;
  it->second.document.reset();
  it->second.reader.reset();
}

void IngestedRequestPayloadState::releaseAll() {
  for (auto& [name, entry] : entries_) {
    entry.phase = Phase::Released;
    entry.ingest_token = 0;
    entry.document.reset();
    entry.reader.reset();
  }
}

void IngestedRequestPayloadState::clearAll() {
  releaseAll();
  entries_.clear();
}

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
