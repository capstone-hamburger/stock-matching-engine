#include "matching_engine/engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace matching_engine {

namespace {

struct OrderRecord {
    OrderId orderId;
    UserId userId;
    OrderType type;
    Price price;
    Quantity originalQuantity;
    Quantity filledQuantity{0};
    Quantity canceledQuantity{0};
    Quantity remainingQuantity;
    OrderStatus status{OrderStatus::Open};
};

[[nodiscard]] bool isValidOrderType(OrderType type) noexcept
{
    return type == OrderType::Buy || type == OrderType::Sell;
}

[[nodiscard]] SubmissionResult reject(SubmissionRejectionReason reason)
{
    return SubmissionResult{
        .accepted = false,
        .rejectionReason = reason,
        .status = OrderStatus::Rejected,
        .filledQuantity = 0,
        .remainingQuantity = 0,
        .trades = {},
    };
}

[[nodiscard]] OrderSnapshot snapshot(const OrderRecord& order)
{
    return OrderSnapshot{
        .orderId = order.orderId,
        .userId = order.userId,
        .type = order.type,
        .price = order.price,
        .originalQuantity = order.originalQuantity,
        .filledQuantity = order.filledQuantity,
        .canceledQuantity = order.canceledQuantity,
        .remainingQuantity = order.remainingQuantity,
        .status = order.status,
    };
}

} // namespace

class Engine::Impl final {
    struct PriceLevel {
        std::deque<OrderId> queue;
        Quantity PriceQuantity{0};
    };

    using BidBook = std::map<Price, PriceLevel, std::greater<Price>>;
    using AskBook = std::map<Price, PriceLevel, std::less<Price>>;

public:
    explicit Impl(StockId stockId)
        : stockId_(stockId)
    {
        if (stockId <= 0) {
            throw std::invalid_argument{"stockId must be positive"};
        }
    }

    [[nodiscard]] StockId stockId() const noexcept
    {
        return stockId_;
    }

    [[nodiscard]] SubmissionResult submit(const OrderRequest& request)
    {
        const auto validationFailure = validate(request);
        if (validationFailure != SubmissionRejectionReason::None) {
            return reject(validationFailure);
        }

        const MatchPreview preview = previewMatch(request);
        if (!hasTradeIdCapacity(preview.tradeCount)
            || !hasBookQuantityCapacity(request.type, request.price, preview.remainingQuantity)) {
            return reject(SubmissionRejectionReason::EngineCapacityExceeded);
        }

        auto [incomingIterator, inserted] = orders_.emplace(
            request.orderId,
            OrderRecord{
                .orderId = request.orderId,
                .userId = request.userId,
                .type = request.type,
                .price = request.price,
                .originalQuantity = request.quantity,
                .remainingQuantity = request.quantity,
            });
        static_cast<void>(inserted);

        OrderRecord& incoming = incomingIterator->second;
        std::vector<Trade> trades;
        trades.reserve(static_cast<std::size_t>(preview.tradeCount));

        if (request.type == OrderType::Buy) {
            matchBuy(incoming, trades);
        } else {
            matchSell(incoming, trades);
        }

        if (incoming.remainingQuantity == 0) {
            incoming.status = OrderStatus::Filled;
        } else {
            incoming.status = incoming.filledQuantity == 0 ? OrderStatus::Open
                                                           : OrderStatus::PartiallyFilled;
            addToBook(incoming);
        }

        return SubmissionResult{
            .accepted = true,
            .rejectionReason = SubmissionRejectionReason::None,
            .status = incoming.status,
            .filledQuantity = incoming.filledQuantity,
            .remainingQuantity = incoming.remainingQuantity,
            .trades = std::move(trades),
        };
    }

    [[nodiscard]] AmendmentResult amend(const AmendmentRequest& request)
    {
        using Reason = AmendmentFailureReason;
        if (request.orderId <= 0) return {.failureReason = Reason::InvalidOrderId};
        if (request.userId <= 0) return {.failureReason = Reason::InvalidUserId};
        const auto it = orders_.find(request.orderId);
        if (it == orders_.end()) return {.failureReason = Reason::OrderNotFound};
        auto& original = it->second;
        if (original.userId != request.userId) return {.failureReason = Reason::NotOwner};
        if (original.status == OrderStatus::Filled) return {.failureReason = Reason::AlreadyFilled};
        if (original.status == OrderStatus::Canceled) return {.failureReason = Reason::AlreadyCanceled};
        if (request.price <= 0 || request.price > maxPrice)
            return {.failureReason = Reason::InvalidPrice};
        const bool priceChanged = request.price != original.price;
        if (request.quantity < 0 || request.quantity > maxOrderQuantity
            || (priceChanged && request.quantity == 0))
            return {.failureReason = Reason::InvalidQuantity};

        if (!priceChanged && request.quantity <= original.remainingQuantity) {
            // A reduction (including zero) retains the existing FIFO position and ID.
            if (request.newOrderId) return {.failureReason = Reason::InvalidNewOrderId};
            const auto reduction = original.remainingQuantity - request.quantity;
            if (request.quantity == 0) {
                static_cast<void>(cancel(request.orderId, request.userId));
            } else {
                auto& level = original.type == OrderType::Buy
                    ? bids_.at(original.price) : asks_.at(original.price);
                level.PriceQuantity -= reduction;
                original.remainingQuantity = request.quantity;
                original.canceledQuantity += reduction;
            }
            return {.success = true, .canceledQuantity = reduction, .order = snapshot(original)};
        }

        if (!request.newOrderId || *request.newOrderId <= 0)
            return {.failureReason = Reason::InvalidNewOrderId};
        if (orders_.contains(*request.newOrderId))
            return {.failureReason = Reason::DuplicateOrderId};
        const OrderRequest replacement{*request.newOrderId, request.userId, original.type,
            request.price, priceChanged ? request.quantity : request.quantity - original.remainingQuantity};
        // Both orders have the same side, so the old order cannot participate in
        // this submission. Accept the new order before removing the old one:
        // validation/capacity rejection then leaves the old order untouched.
        // The engine worker serializes the whole amendment; no observer sees
        // the temporary coexistence. References survive unordered_map rehash.
        auto submitted = submit(replacement);
        if (!submitted.accepted) {
            return {.failureReason = Reason::EngineCapacityExceeded};
        }
        Quantity canceled = 0;
        if (priceChanged) canceled = cancel(request.orderId, request.userId).canceledQuantity;
        return {.success = true, .canceledQuantity = canceled, .order = snapshot(original),
            .newOrder = order(*request.newOrderId), .trades = std::move(submitted.trades)};
    }

    [[nodiscard]] CancellationResult cancel(OrderId orderId, UserId requestingUserId)
    {
        if (orderId <= 0) {
            return {.failureReason = CancellationFailureReason::InvalidOrderId};
        }
        if (requestingUserId <= 0) {
            return {.failureReason = CancellationFailureReason::InvalidUserId};
        }

        const auto iterator = orders_.find(orderId);
        if (iterator == orders_.end()) {
            return {.failureReason = CancellationFailureReason::OrderNotFound};
        }

        OrderRecord& order = iterator->second;
        if (order.userId != requestingUserId) {
            return {.failureReason = CancellationFailureReason::NotOwner};
        }
        if (order.status == OrderStatus::Filled) {
            return {.failureReason = CancellationFailureReason::AlreadyFilled};
        }
        if (order.status == OrderStatus::Canceled) {
            return {.failureReason = CancellationFailureReason::AlreadyCanceled};
        }

        removeFromBook(order);
        const Quantity canceledQuantity = order.remainingQuantity;
        order.canceledQuantity += canceledQuantity;
        order.remainingQuantity = 0;
        order.status = OrderStatus::Canceled;

        return {
            .success = true,
            .canceledQuantity = canceledQuantity,
            .failureReason = CancellationFailureReason::None,
        };
    }

    [[nodiscard]] std::optional<OrderSnapshot> order(OrderId orderId) const
    {
        const auto iterator = orders_.find(orderId);
        if (iterator == orders_.end()) {
            return std::nullopt;
        }
        return snapshot(iterator->second);
    }

    [[nodiscard]] OrderBookSnapshot orderBook(std::size_t depth) const
    {
        const auto levels = [depth](const auto& book) {
            std::vector<matching_engine::PriceLevel> result;
            const auto count = std::min(depth, book.size());
            result.reserve(count);
            auto it = book.begin();
            for (std::size_t i = 0; i < count; ++i, ++it) {
                result.push_back({it->first, it->second.PriceQuantity});
            }
            return result;
        };
        return {levels(bids_), levels(asks_)};
    }

    [[nodiscard]] std::optional<Price> lastTradePrice() const noexcept
    {
        return lastTradePrice_;
    }

private:
    struct MatchPreview {
        Quantity remainingQuantity;
        Quantity tradeCount;
    };

    [[nodiscard]] SubmissionRejectionReason validate(const OrderRequest& request) const
    {
        if (request.orderId <= 0) {
            return SubmissionRejectionReason::InvalidOrderId;
        }
        if (request.userId <= 0) {
            return SubmissionRejectionReason::InvalidUserId;
        }
        if (!isValidOrderType(request.type)) {
            return SubmissionRejectionReason::InvalidOrderType;
        }
        if (request.price <= 0 || request.price > maxPrice) {
            return SubmissionRejectionReason::InvalidPrice;
        }
        if (request.quantity <= 0 || request.quantity > maxOrderQuantity) {
            return SubmissionRejectionReason::InvalidQuantity;
        }
        if (orders_.contains(request.orderId)) {
            return SubmissionRejectionReason::DuplicateOrderId;
        }
        return SubmissionRejectionReason::None;
    }

    [[nodiscard]] MatchPreview previewMatch(const OrderRequest& request) const
    {
        MatchPreview result{request.quantity, 0};

        const auto visitQueue = [this, &result](const std::deque<OrderId>& queue) {
            for (const OrderId orderId : queue) {
                if (result.remainingQuantity == 0) {
                    break;
                }
                const OrderRecord& resting = orders_.at(orderId);
                const Quantity matched = std::min(result.remainingQuantity, resting.remainingQuantity);
                result.remainingQuantity -= matched;
                ++result.tradeCount;
            }
        };

        if (request.type == OrderType::Buy) {
            for (const auto& [price, level] : asks_) {
                if (price > request.price || result.remainingQuantity == 0) {
                    break;
                }
                visitQueue(level.queue);
            }
        } else {
            for (const auto& [price, level] : bids_) {
                if (price < request.price || result.remainingQuantity == 0) {
                    break;
                }
                visitQueue(level.queue);
            }
        }
        return result;
    }

    [[nodiscard]] bool hasTradeIdCapacity(Quantity tradeCount) const noexcept
    {
        if (tradeCount == 0) {
            return true;
        }
        if (!nextTradeId_.has_value()) {
            return false;
        }

        const auto available = static_cast<std::uint64_t>(
            std::numeric_limits<TradeId>::max() - *nextTradeId_)
            + std::uint64_t{1};
        return static_cast<std::uint64_t>(tradeCount) <= available;
    }

    [[nodiscard]] bool hasBookQuantityCapacity(
        OrderType type,
        Price price,
        Quantity quantity) const
    {
        if (quantity == 0) {
            return true;
        }

        Quantity current = 0;
        if (type == OrderType::Buy) {
            const auto iterator = bids_.find(price);
            if (iterator != bids_.end()) {
                current = iterator->second.PriceQuantity;
            }
        } else {
            const auto iterator = asks_.find(price);
            if (iterator != asks_.end()) {
                current = iterator->second.PriceQuantity;
            }
        }

        return current <= std::numeric_limits<Quantity>::max() - quantity;
    }

    void matchBuy(OrderRecord& incoming, std::vector<Trade>& trades)
    {
        while (incoming.remainingQuantity > 0 && !asks_.empty()) {
            auto level = asks_.begin();
            if (level->first > incoming.price) {
                break;
            }

            auto& queue = level->second.queue;
            while (incoming.remainingQuantity > 0 && !queue.empty()) {
                OrderRecord& resting = orders_.at(queue.front());
                executeTrade(incoming, resting, level->second, trades);
                if (resting.remainingQuantity == 0) {
                    queue.pop_front();
                }
            }

            if (queue.empty()) {
                asks_.erase(level);
            }
        }
    }

    void matchSell(OrderRecord& incoming, std::vector<Trade>& trades)
    {
        while (incoming.remainingQuantity > 0 && !bids_.empty()) {
            auto level = bids_.begin();
            if (level->first < incoming.price) {
                break;
            }

            auto& queue = level->second.queue;
            while (incoming.remainingQuantity > 0 && !queue.empty()) {
                OrderRecord& resting = orders_.at(queue.front());
                executeTrade(incoming, resting, level->second, trades);
                if (resting.remainingQuantity == 0) {
                    queue.pop_front();
                }
            }

            if (queue.empty()) {
                bids_.erase(level);
            }
        }
    }

    void executeTrade(
        OrderRecord& incoming,
        OrderRecord& resting,
        PriceLevel& restingLevel,
        std::vector<Trade>& trades)
    {
        const Quantity tradedQuantity = std::min(
            incoming.remainingQuantity,
            resting.remainingQuantity);
        const TradeId tradeId = *nextTradeId_;

        trades.push_back(Trade{
            .tradeId = tradeId,
            .buyOrderId = incoming.type == OrderType::Buy ? incoming.orderId : resting.orderId,
            .sellOrderId = incoming.type == OrderType::Sell ? incoming.orderId : resting.orderId,
            .price = resting.price,
            .quantity = tradedQuantity,
            .executedAt = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count(),
        });

        if (tradeId == std::numeric_limits<TradeId>::max()) {
            nextTradeId_ = std::nullopt;
        } else {
            nextTradeId_ = tradeId + 1;
        }

        incoming.filledQuantity += tradedQuantity;
        incoming.remainingQuantity -= tradedQuantity;
        resting.filledQuantity += tradedQuantity;
        resting.remainingQuantity -= tradedQuantity;
        restingLevel.PriceQuantity -= tradedQuantity;
        resting.status = resting.remainingQuantity == 0 ? OrderStatus::Filled
                                                        : OrderStatus::PartiallyFilled;
        lastTradePrice_ = resting.price;
    }

    void addToBook(const OrderRecord& order)
    {
        auto& level = order.type == OrderType::Buy ? bids_[order.price] : asks_[order.price];
        level.queue.push_back(order.orderId);
        level.PriceQuantity += order.remainingQuantity;
    }

    void removeFromBook(const OrderRecord& order)
    {
        const auto removeOrderId = [&order](auto& book) {
            const auto level = book.find(order.price);
            if (level == book.end()) {
                return;
            }

            auto& queue = level->second.queue;
            const auto position = std::find(queue.begin(), queue.end(), order.orderId);
            if (position != queue.end()) {
                queue.erase(position);
                level->second.PriceQuantity -= order.remainingQuantity;
            }
            if (queue.empty()) {
                book.erase(level);
            }
        };

        if (order.type == OrderType::Buy) {
            removeOrderId(bids_);
        } else {
            removeOrderId(asks_);
        }
    }

    StockId stockId_;
    std::unordered_map<OrderId, OrderRecord> orders_;
    BidBook bids_;
    AskBook asks_;
    std::optional<Price> lastTradePrice_;
    std::optional<TradeId> nextTradeId_{TradeId{1}};
};

Engine::Engine(StockId stockId)
    : impl_(std::make_unique<Impl>(stockId))
{
}

Engine::~Engine() = default;
Engine::Engine(Engine&&) noexcept = default;
Engine& Engine::operator=(Engine&&) noexcept = default;

StockId Engine::stockId() const noexcept
{
    return impl_->stockId();
}

SubmissionResult Engine::submit(const OrderRequest& request)
{
    return impl_->submit(request);
}

AmendmentResult Engine::amend(const AmendmentRequest& request)
{
    return impl_->amend(request);
}

CancellationResult Engine::cancel(OrderId orderId, UserId requestingUserId)
{
    return impl_->cancel(orderId, requestingUserId);
}

std::optional<OrderSnapshot> Engine::order(OrderId orderId) const
{
    return impl_->order(orderId);
}

OrderBookSnapshot Engine::orderBook() const
{
    return orderBook(std::numeric_limits<std::size_t>::max());
}

OrderBookSnapshot Engine::orderBook(std::size_t depth) const
{
    return impl_->orderBook(depth);
}

std::optional<Price> Engine::lastTradePrice() const noexcept
{
    return impl_->lastTradePrice();
}

} // namespace matching_engine
