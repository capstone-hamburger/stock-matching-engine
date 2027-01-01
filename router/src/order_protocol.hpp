#pragma once

#include "matching_engine/models.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <variant>
#include <stdexcept>
#include <string>
#include <string_view>

namespace matching_engine::protocol {

struct IncomingOrder {
    StockId stockId;
    OrderRequest request;
};

struct CurrentPriceRequest {
    StockId stockId;
};

struct OrderBookSubscriptionRequest {
    StockId stockId;
    bool subscribe;
};

struct CancelOrderRequest {
    StockId stockId;
    OrderId orderId;
    UserId userId;
};

struct AmendOrderRequest {
    StockId stockId;
    AmendmentRequest request;
};

using IncomingRequest = std::variant<IncomingOrder, CurrentPriceRequest, CancelOrderRequest,
    OrderBookSubscriptionRequest, AmendOrderRequest>;

class PacketError final : public std::runtime_error {
public:
    PacketError(std::string code, std::string message);
    std::string code;
};

[[nodiscard]] IncomingRequest parseRequest(std::string_view payload);
[[nodiscard]] std::string orderBookSubscriptionResult(StockId stockId, bool subscribed);
[[nodiscard]] std::string orderBookSnapshot(StockId stockId, const OrderBookSnapshot& snapshot);
[[nodiscard]] std::string currentPriceResult(StockId stockId, std::optional<Price> price);
[[nodiscard]] std::string amendmentResult(
    const AmendOrderRequest& request, const AmendmentResult& result);
[[nodiscard]] std::string cancellationResult(
    const CancelOrderRequest& request, const CancellationResult& result);
[[nodiscard]] std::string error(std::string_view code, std::string_view message);
[[nodiscard]] std::string orderResult(const IncomingOrder& order, const SubmissionResult& result);

} // namespace matching_engine::protocol
