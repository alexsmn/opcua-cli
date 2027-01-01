// What `subscribe` reports about items that stop: only the server ending the
// subscription may be reported as such.

#include <gtest/gtest.h>

#include <functional>
#include <optional>

#include <open62541/client_highlevel_async.h>

#include "opcua_client.h"
#include "test_server.h"

namespace {

struct Outcome {
  std::vector<std::uint64_t> counts;
  std::vector<double> last_seen;
  std::vector<char> server_deleted;
};

Outcome Subscribe(const TestServer& server,
                  const std::vector<std::string>& nodes,
                  double seconds,
                  const std::function<void(std::uint32_t)>& while_running,
                  const SecurityOptions& options = {}) {
  OpcuaClient client{options};
  client.Connect(server.url());
  Outcome outcome;
  client.SubscribeValues(
      nodes, seconds,
      [&](std::uint32_t subscription_id, const auto&, const auto&) {
        while_running(subscription_id);
      },
      outcome.counts, outcome.last_seen, outcome.server_deleted);
  return outcome;
}

// Moves a subscription to another session. The server tells the session that
// lost it with a StatusChangeNotification, the same message it sends when it
// drops a subscription (OPC UA Part 4 §5.14.7).
void TakeOver(opcua::Client& client, std::uint32_t subscription_id) {
  UA_TransferSubscriptionsRequest request;
  UA_TransferSubscriptionsRequest_init(&request);
  request.subscriptionIds = &subscription_id;
  request.subscriptionIdsSize = 1;

  // Unset until the response has arrived. The asynchronous call because the
  // library has no synchronous one for this service.
  std::optional<UA_StatusCode> status;
  const auto on_response = [](UA_Client*, void* out, UA_UInt32, void* raw) {
    const auto& response =
        *static_cast<const UA_TransferSubscriptionsResponse*>(raw);
    *static_cast<std::optional<UA_StatusCode>*>(out) =
        response.resultsSize == 1 ? response.results[0].statusCode
                                  : response.responseHeader.serviceResult;
  };
  ASSERT_EQ(
      __UA_Client_AsyncService(
          client.handle(), &request,
          &UA_TYPES[UA_TYPES_TRANSFERSUBSCRIPTIONSREQUEST], on_response,
          &UA_TYPES[UA_TYPES_TRANSFERSUBSCRIPTIONSRESPONSE], &status, nullptr),
      UA_STATUSCODE_GOOD);
  // Ends: the client answers a request that times out with a Bad status.
  while (!status) {
    client.runIterate(50);
  }
  EXPECT_EQ(*status, UA_STATUSCODE_GOOD);
}

TEST(Subscribe, NormalEndIsNotReportedAsDeletedByTheServer) {
  const TestServer server;
  const Outcome outcome =
      Subscribe(server, {"ns=1;s=answer"}, 1.0, [](std::uint32_t) {});
  EXPECT_GE(outcome.counts[0], 1u);
  EXPECT_FALSE(outcome.server_deleted[0]);
}

TEST(Subscribe, RefusedItemIsNotReportedAsDeletedByTheServer) {
  const TestServer server;
  const Outcome outcome =
      Subscribe(server, {"ns=1;s=missing"}, 0.3, [](std::uint32_t) {});
  EXPECT_EQ(outcome.counts[0], 0u);
  EXPECT_FALSE(outcome.server_deleted[0]);
}

TEST(Subscribe, LosingTheSubscriptionIsReported) {
  const TestServer server;
  opcua::Client other;
  other.connect(server.url());
  const Outcome outcome =
      Subscribe(server, {"ns=1;s=answer", "ns=1;s=missing"}, 2.0,
                [&](std::uint32_t id) { TakeOver(other, id); });
  EXPECT_TRUE(outcome.server_deleted[0]);
  EXPECT_FALSE(outcome.server_deleted[1]) << "it never existed";
}

// The client then calls the callbacks from its destructor, after
// SubscribeValues has returned. A build with -fsanitize=address fails here if
// they refer to its locals.
TEST(Subscribe, ServerThatStopsAnsweringIsHarmless) {
  TestServer server;
  SecurityOptions options;
  options.timeout_seconds = 0.5;
  const Outcome outcome = Subscribe(
      server, {"ns=1;s=answer"}, 0.2, [&](std::uint32_t) { server.Hang(); },
      options);
  EXPECT_FALSE(outcome.server_deleted[0]);
}

}  // namespace
