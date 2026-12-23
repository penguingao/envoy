#include <cstdint>
#include <optional>
#include <string>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ingested_request_payload_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

using CheckoutResult = IngestedRequestPayloadState::CheckoutResult;
using CheckoutStatus = IngestedRequestPayloadState::CheckoutStatus;

TEST(IngestedRequestPayloadStateTest, FilterStateGetOrCreateReusesSingleInstance) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Request);
  EXPECT_EQ(IngestedRequestPayloadState::findMutable(filter_state), nullptr);

  // Release and clear helpers are no-ops before any state object is stored.
  IngestedRequestPayloadState::releaseAllInFilterState(filter_state);
  IngestedRequestPayloadState::clearAllInFilterState(filter_state);
  EXPECT_EQ(IngestedRequestPayloadState::findMutable(filter_state), nullptr);

  IngestedRequestPayloadState& created = IngestedRequestPayloadState::getOrCreate(filter_state);
  EXPECT_EQ(IngestedRequestPayloadState::findMutable(filter_state), &created);
  EXPECT_EQ(&IngestedRequestPayloadState::getOrCreate(filter_state), &created);
}

TEST(IngestedRequestPayloadStateTest, CommitParsedClonesDocumentIndependentlyAcrossCheckouts) {
  IngestedRequestPayloadState state;
  Buffer::OwnedImpl raw("offloaded-prompt");
  PayloadReaderSharedPtr reader = PayloadReader::fromInMemory(raw);

  JsonWithExtBuf original;
  original.setJson(nlohmann::json{
      {"model", "gpt-4o"},
      {"prompt", JsonWithExtBuf::makeExternalRef({0, 16})},
  });

  std::optional<uint64_t> token = state.tryBeginIngest("upstream_aipm", 42);
  ASSERT_TRUE(token.has_value());
  state.commitParsed("upstream_aipm", 42, original, reader);

  CheckoutResult retry1 = state.checkout("upstream_aipm", 42);
  ASSERT_EQ(retry1.status, CheckoutStatus::Hit);
  ASSERT_TRUE(retry1.payload.has_value());
  ASSERT_TRUE(retry1.payload->document.has_value());
  EXPECT_EQ(retry1.payload->reader, reader);
  EXPECT_EQ(retry1.payload->document->payloadReader(), reader);
  EXPECT_EQ(retry1.payload->document->json()["model"], "gpt-4o");

  // Mutating Attempt 2's checked-out DOM must not affect Attempt 3's checkout.
  retry1.payload->document->json()["model"] = "claude-sonnet-4";

  CheckoutResult retry2 = state.checkout("upstream_aipm", 42);
  ASSERT_EQ(retry2.status, CheckoutStatus::Hit);
  ASSERT_TRUE(retry2.payload.has_value());
  ASSERT_TRUE(retry2.payload->document.has_value());
  EXPECT_EQ(retry2.payload->document->json()["model"], "gpt-4o");
  EXPECT_TRUE(JsonWithExtBuf::isExternalRef(retry2.payload->document->json()["prompt"]));
  EXPECT_EQ(retry2.payload->document->payloadReader(), reader);
}

TEST(IngestedRequestPayloadStateTest, CommitPassthroughReturnsReaderWithoutDocument) {
  IngestedRequestPayloadState state;
  Buffer::OwnedImpl raw("non-json-payload");
  PayloadReaderSharedPtr reader = PayloadReader::fromInMemory(raw);

  state.commitPassthrough("upstream_aipm", 11, reader);

  CheckoutResult result = state.checkout("upstream_aipm", 11);
  ASSERT_EQ(result.status, CheckoutStatus::Hit);
  ASSERT_TRUE(result.payload.has_value());
  EXPECT_EQ(result.payload->reader, reader);
  EXPECT_FALSE(result.payload->document.has_value());
}

TEST(IngestedRequestPayloadStateTest, ConcurrentIngestAndAbortTransitions) {
  IngestedRequestPayloadState state;

  std::optional<uint64_t> token1 = state.tryBeginIngest("upstream_aipm", 7);
  ASSERT_TRUE(token1.has_value());
  EXPECT_EQ(state.checkout("upstream_aipm", 7).status, CheckoutStatus::IngestingElsewhere);
  EXPECT_FALSE(state.tryBeginIngest("upstream_aipm", 7).has_value());

  // Zero, mismatched, and wrong-stream/config abort tokens are ignored.
  state.abortIngest("upstream_aipm", 7, /*ingest_token=*/0, /*had_body_bytes=*/true);
  state.abortIngest("upstream_aipm", 7, *token1 + 1, /*had_body_bytes=*/true);
  state.abortIngest("upstream_aipm", 8, *token1, /*had_body_bytes=*/true);
  state.abortIngest("other_aipm", 7, *token1, /*had_body_bytes=*/true);
  EXPECT_EQ(state.checkout("upstream_aipm", 7).status, CheckoutStatus::IngestingElsewhere);

  // Aborting with zero body bytes removes the slot cleanly.
  state.abortIngest("upstream_aipm", 7, *token1, /*had_body_bytes=*/false);
  EXPECT_EQ(state.checkout("upstream_aipm", 7).status, CheckoutStatus::NotFound);

  // Aborting mid-upload after receiving body bytes marks PriorAttemptFailed, while still allowing
  // a full offset-0 router replay to re-ingest.
  std::optional<uint64_t> token2 = state.tryBeginIngest("upstream_aipm", 7);
  ASSERT_TRUE(token2.has_value());
  state.abortIngest("upstream_aipm", 7, *token2, /*had_body_bytes=*/true);
  EXPECT_EQ(state.checkout("upstream_aipm", 7).status, CheckoutStatus::PriorAttemptFailed);

  std::optional<uint64_t> token3 = state.tryBeginIngest("upstream_aipm", 7);
  ASSERT_TRUE(token3.has_value());
  Buffer::OwnedImpl raw("re-ingested");
  state.commitPassthrough("upstream_aipm", 7, PayloadReader::fromInMemory(raw));
  EXPECT_EQ(state.checkout("upstream_aipm", 7).status, CheckoutStatus::Hit);

  // Aborting after commit is ignored; a new stream_id resets the slot for tryBeginIngest().
  state.abortIngest("upstream_aipm", 7, *token3, /*had_body_bytes=*/true);
  EXPECT_EQ(state.checkout("upstream_aipm", 7).status, CheckoutStatus::Hit);
  std::optional<uint64_t> token4 = state.tryBeginIngest("upstream_aipm", 8);
  ASSERT_TRUE(token4.has_value());
  EXPECT_EQ(state.checkout("upstream_aipm", 8).status, CheckoutStatus::IngestingElsewhere);
}

TEST(IngestedRequestPayloadStateTest, FailedReaderAndExplicitInvalidateDropReader) {
  IngestedRequestPayloadState state;
  PayloadReaderSharedPtr pending_reader = PayloadReader::createPendingExternal(32);

  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4o"}});
  state.commitParsed("upstream_aipm", 9, doc, pending_reader);
  EXPECT_EQ(pending_reader.use_count(), 3); // local + entry.reader + entry.document.payloadReader

  pending_reader->failExternalHandoff();
  CheckoutResult failed_checkout = state.checkout("upstream_aipm", 9);
  EXPECT_EQ(failed_checkout.status, CheckoutStatus::PriorAttemptFailed);
  EXPECT_EQ(pending_reader.use_count(), 1);

  // Explicit invalidate() on a healthy committed entry also drops its reader immediately.
  Buffer::OwnedImpl raw("healthy");
  PayloadReaderSharedPtr healthy_reader = PayloadReader::fromInMemory(raw);
  std::optional<uint64_t> token = state.tryBeginIngest("upstream_aipm", 9);
  ASSERT_TRUE(token.has_value());
  state.commitPassthrough("upstream_aipm", 9, healthy_reader);
  EXPECT_EQ(healthy_reader.use_count(), 2);

  // Calls to invalidate() for a missing entry or mismatched stream_id are ignored.
  state.invalidate("other_aipm", 9);
  state.invalidate("upstream_aipm", 10);
  EXPECT_EQ(state.checkout("upstream_aipm", 9).status, CheckoutStatus::Hit);

  state.invalidate("upstream_aipm", 9);
  EXPECT_EQ(healthy_reader.use_count(), 1);
  EXPECT_EQ(state.checkout("upstream_aipm", 9).status, CheckoutStatus::PriorAttemptFailed);
}

TEST(IngestedRequestPayloadStateTest, CommitGuardsAndNullOrFailedReaders) {
  IngestedRequestPayloadState state;
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4o"}});

  // Null and already-failed readers record PriorAttemptFailed for both parsed and passthrough.
  state.commitParsed("parsed_null", 1, doc, nullptr);
  EXPECT_EQ(state.checkout("parsed_null", 1).status, CheckoutStatus::PriorAttemptFailed);
  state.commitParsed("parsed_failed", 1, doc, PayloadReader::createFailed());
  EXPECT_EQ(state.checkout("parsed_failed", 1).status, CheckoutStatus::PriorAttemptFailed);

  state.commitPassthrough("passthrough_null", 1, nullptr);
  EXPECT_EQ(state.checkout("passthrough_null", 1).status, CheckoutStatus::PriorAttemptFailed);
  state.commitPassthrough("passthrough_failed", 1, PayloadReader::createFailed());
  EXPECT_EQ(state.checkout("passthrough_failed", 1).status, CheckoutStatus::PriorAttemptFailed);

  // A second commit cannot overwrite an existing healthy committed entry on the same stream_id,
  // but it can replace a committed entry whose reader has since failed.
  Buffer::OwnedImpl first_raw("first");
  Buffer::OwnedImpl second_raw("second");
  PayloadReaderSharedPtr first_reader = PayloadReader::fromInMemory(first_raw);
  PayloadReaderSharedPtr second_reader = PayloadReader::fromInMemory(second_raw);
  state.commitPassthrough("upstream_aipm", 5, first_reader);
  state.commitPassthrough("upstream_aipm", 5, second_reader);
  EXPECT_EQ(state.checkout("upstream_aipm", 5).payload->reader, first_reader);

  PayloadReaderSharedPtr failing_reader = PayloadReader::createPendingExternal(16);
  state.commitPassthrough("upstream_failed_commit", 5, failing_reader);
  failing_reader->failExternalHandoff();
  state.commitPassthrough("upstream_failed_commit", 5, second_reader);
  EXPECT_EQ(state.checkout("upstream_failed_commit", 5).payload->reader, second_reader);

  // Committing with a new stream_id replaces the stale entry.
  state.commitParsed("upstream_aipm", 6, doc, second_reader);
  CheckoutResult replaced = state.checkout("upstream_aipm", 6);
  ASSERT_EQ(replaced.status, CheckoutStatus::Hit);
  EXPECT_EQ(replaced.payload->reader, second_reader);

  // Committing or invalidating onto a released entry is ignored.
  state.release("upstream_aipm", 6);
  state.commitParsed("upstream_aipm", 6, doc, first_reader);
  state.invalidate("upstream_aipm", 6);
  EXPECT_EQ(state.checkout("upstream_aipm", 6).status, CheckoutStatus::Released);
}

TEST(IngestedRequestPayloadStateTest, PerFilterIsolationReleaseAndStreamIdRedirectReset) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Request);
  IngestedRequestPayloadState& state = IngestedRequestPayloadState::getOrCreate(filter_state);

  Buffer::OwnedImpl raw_a("payload-a");
  Buffer::OwnedImpl raw_b("payload-b");
  PayloadReaderSharedPtr reader_a = PayloadReader::fromInMemory(raw_a);
  PayloadReaderSharedPtr reader_b = PayloadReader::fromInMemory(raw_b);

  state.commitPassthrough("aipm_a", 100, reader_a);
  state.commitPassthrough("aipm_b", 100, reader_b);
  EXPECT_EQ(reader_a.use_count(), 2);
  EXPECT_EQ(reader_b.use_count(), 2);

  // Releasing a missing entry or wrong stream_id is a no-op.
  state.release("missing", 100);
  state.release("aipm_a", 999);
  EXPECT_FALSE(state.isReleased("missing", 100));
  EXPECT_FALSE(state.isReleased("aipm_a", 100));

  // Releasing `aipm_a` drops `reader_a` immediately while leaving `aipm_b` intact.
  state.release("aipm_a", 100);
  EXPECT_EQ(reader_a.use_count(), 1);
  EXPECT_TRUE(state.isReleased("aipm_a", 100));
  EXPECT_FALSE(state.isReleased("aipm_a", 101));
  EXPECT_EQ(state.checkout("aipm_a", 100).status, CheckoutStatus::Released);
  EXPECT_EQ(state.checkout("aipm_b", 100).status, CheckoutStatus::Hit);

  // Committing onto an already-released entry is ignored.
  state.commitPassthrough("aipm_a", 100, reader_b);
  EXPECT_EQ(state.checkout("aipm_a", 100).status, CheckoutStatus::Released);

  // A new stream_id (upstream internal redirect) drops the stale entry and returns NotFound.
  EXPECT_EQ(state.checkout("aipm_a", 101).status, CheckoutStatus::NotFound);

  // Downstream releaseAllInFilterState drops all remaining readers.
  IngestedRequestPayloadState::releaseAllInFilterState(filter_state);
  EXPECT_EQ(reader_b.use_count(), 1);
  EXPECT_EQ(state.checkout("aipm_b", 100).status, CheckoutStatus::Released);

  IngestedRequestPayloadState::clearAllInFilterState(filter_state);
  EXPECT_EQ(state.checkout("aipm_b", 100).status, CheckoutStatus::NotFound);
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
