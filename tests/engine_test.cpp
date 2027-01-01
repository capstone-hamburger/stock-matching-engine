#include "matching_engine/engine.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

using matching_engine::CancellationFailureReason;
using matching_engine::Engine;
using matching_engine::OrderRequest;
using matching_engine::OrderStatus;
using matching_engine::OrderType;
using matching_engine::SubmissionRejectionReason;

class TestContext final {
public:
    void expect(bool condition, std::string_view message)
    {
        if (!condition) {
            ++failureCount_;
            std::cerr << "FAIL: " << message << '\n';
        }
    }

    [[nodiscard]] int failureCount() const noexcept
    {
        return failureCount_;
    }

private:
    int failureCount_{0};
};

[[nodiscard]] OrderRequest request(
    matching_engine::OrderId orderId,
    matching_engine::UserId userId,
    OrderType type,
    matching_engine::Price price,
    matching_engine::Quantity quantity)
{
    return {orderId, userId, type, price, quantity};
}

void testValidationAndIdPolicy(TestContext& test)
{
    bool threw = false;
    try {
        Engine invalidEngine{0};
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    test.expect(threw, "non-positive stockId must be rejected");

    Engine engine{101};
    test.expect(engine.stockId() == 101, "engine must retain its stockId");

    const auto expectRejected = [&test, &engine](
                                    const OrderRequest& value,
                                    SubmissionRejectionReason reason) {
        const auto result = engine.submit(value);
        test.expect(!result.accepted, "invalid order must not be accepted");
        test.expect(result.rejectionReason == reason, "invalid order reason must match");
        test.expect(result.status == OrderStatus::Rejected, "invalid order status must be rejected");
        test.expect(result.filledQuantity == 0 && result.remainingQuantity == 0,
            "invalid order quantities must be zero");
        test.expect(result.trades.empty(), "invalid order must not create trades");
    };

    expectRejected(request(0, 1, OrderType::Buy, 100, 1),
        SubmissionRejectionReason::InvalidOrderId);
    expectRejected(request(1, 0, OrderType::Buy, 100, 1),
        SubmissionRejectionReason::InvalidUserId);
    expectRejected(request(2, 1, static_cast<OrderType>(99), 100, 1),
        SubmissionRejectionReason::InvalidOrderType);
    expectRejected(request(3, 1, OrderType::Buy, 0, 1),
        SubmissionRejectionReason::InvalidPrice);
    expectRejected(request(4, 1, OrderType::Buy, matching_engine::maxPrice + 1, 1),
        SubmissionRejectionReason::InvalidPrice);
    expectRejected(request(5, 1, OrderType::Buy, 100, 0),
        SubmissionRejectionReason::InvalidQuantity);
    expectRejected(request(6, 1, OrderType::Buy, 100, matching_engine::maxOrderQuantity + 1),
        SubmissionRejectionReason::InvalidQuantity);

    test.expect(engine.orderBook().bids.empty() && engine.orderBook().asks.empty(),
        "rejections must leave the book unchanged");
    test.expect(!engine.lastTradePrice().has_value(),
        "rejections must leave last trade price empty");

    const auto corrected = engine.submit(request(6, 1, OrderType::Buy, 100, 5));
    test.expect(corrected.accepted, "an ID from a rejected order may be reused");
    const auto canceled = engine.cancel(6, 1);
    test.expect(canceled.success && canceled.canceledQuantity == 5,
        "accepted order must be cancellable");

    expectRejected(request(6, 1, OrderType::Buy, 100, 5),
        SubmissionRejectionReason::DuplicateOrderId);
}

void testBuyPriceTimePriorityAndContinuousMatching(TestContext& test)
{
    Engine engine{202};

    test.expect(engine.submit(request(10, 2, OrderType::Sell, 102, 3)).accepted,
        "first ask must be accepted");
    test.expect(engine.submit(request(11, 3, OrderType::Sell, 101, 2)).accepted,
        "second ask must be accepted");
    test.expect(engine.submit(request(12, 4, OrderType::Sell, 101, 4)).accepted,
        "third ask must be accepted");

    const auto before = engine.orderBook();
    test.expect(before.asks.size() == 2, "asks must aggregate into two price levels");
    test.expect(before.asks[0].price == 101 && before.asks[0].quantity == 6,
        "lowest ask must be first and aggregate FIFO orders");
    test.expect(before.asks[1].price == 102 && before.asks[1].quantity == 3,
        "higher ask must follow");
    test.expect(!engine.lastTradePrice().has_value(),
        "resting orders must not set a last trade price");

    const auto beforeExecution = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now()).time_since_epoch().count();
    const auto result = engine.submit(request(20, 5, OrderType::Buy, 102, 8));
    const auto afterExecution = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now()).time_since_epoch().count();
    test.expect(result.accepted && result.status == OrderStatus::Filled,
        "crossing buy must fill completely");
    test.expect(result.filledQuantity == 8 && result.remainingQuantity == 0,
        "buy fill quantities must match");
    test.expect(result.trades.size() == 3, "buy must match three resting orders");
    for (const auto& trade : result.trades) {
        test.expect(trade.executedAt >= beforeExecution && trade.executedAt <= afterExecution,
            "each trade must record execution time in UTC epoch milliseconds");
    }

    if (result.trades.size() == 3) {
        test.expect(result.trades[0].tradeId == 1
                && result.trades[0].sellOrderId == 11
                && result.trades[0].price == 101
                && result.trades[0].quantity == 2,
            "lowest ask and earlier FIFO order must trade first");
        test.expect(result.trades[1].tradeId == 2
                && result.trades[1].sellOrderId == 12
                && result.trades[1].price == 101
                && result.trades[1].quantity == 4,
            "second FIFO order at the same price must trade second");
        test.expect(result.trades[2].tradeId == 3
                && result.trades[2].sellOrderId == 10
                && result.trades[2].price == 102
                && result.trades[2].quantity == 2,
            "next price level must trade last at resting price");
    }

    const auto partiallyFilled = engine.order(10);
    test.expect(partiallyFilled.has_value(), "resting order must remain queryable");
    if (partiallyFilled) {
        test.expect(partiallyFilled->status == OrderStatus::PartiallyFilled
                && partiallyFilled->filledQuantity == 2
                && partiallyFilled->remainingQuantity == 1,
            "resting ask must retain its partial remainder");
    }

    const auto after = engine.orderBook();
    test.expect(after.bids.empty(), "filled incoming buy must not rest");
    test.expect(after.asks.size() == 1
            && after.asks[0].price == 102
            && after.asks[0].quantity == 1,
        "only the unmatched ask remainder must remain");
    test.expect(engine.lastTradePrice() == 102,
        "last trade price must equal the final execution price");
}

void testSellMatchesHighestBidAtRestingPrices(TestContext& test)
{
    Engine engine{303};
    static_cast<void>(engine.submit(request(1, 10, OrderType::Buy, 99, 3)));
    static_cast<void>(engine.submit(request(2, 20, OrderType::Buy, 100, 2)));
    static_cast<void>(engine.submit(request(3, 30, OrderType::Buy, 100, 4)));

    const auto before = engine.orderBook();
    test.expect(before.bids.size() == 2, "bids must aggregate into two price levels");
    test.expect(before.bids[0].price == 100 && before.bids[0].quantity == 6,
        "highest bid must be first and aggregate FIFO orders");
    test.expect(before.bids[1].price == 99 && before.bids[1].quantity == 3,
        "lower bid must follow");

    const auto result = engine.submit(request(4, 40, OrderType::Sell, 98, 10));
    test.expect(result.status == OrderStatus::PartiallyFilled,
        "oversized sell must remain partially filled");
    test.expect(result.filledQuantity == 9 && result.remainingQuantity == 1,
        "sell quantities must include all crossed bids");
    test.expect(result.trades.size() == 3, "sell must match all three bid orders");

    if (result.trades.size() == 3) {
        test.expect(result.trades[0].buyOrderId == 2 && result.trades[0].price == 100,
            "highest and earliest bid must trade first");
        test.expect(result.trades[1].buyOrderId == 3 && result.trades[1].price == 100,
            "same-price later bid must trade second");
        test.expect(result.trades[2].buyOrderId == 1 && result.trades[2].price == 99,
            "lower bid must trade after higher bids");
    }

    const auto book = engine.orderBook();
    test.expect(book.bids.empty(), "all crossed bids must be removed");
    test.expect(book.asks.size() == 1
            && book.asks[0].price == 98
            && book.asks[0].quantity == 1,
        "incoming sell remainder must rest at its limit price");
    test.expect(engine.lastTradePrice() == 99,
        "sell must update last price to final resting bid price");
}

void testCancellationAndLastPrice(TestContext& test)
{
    Engine engine{404};
    static_cast<void>(engine.submit(request(1, 10, OrderType::Buy, 100, 10)));
    const auto fill = engine.submit(request(2, 20, OrderType::Sell, 100, 4));
    test.expect(fill.status == OrderStatus::Filled, "small sell must fill");
    test.expect(engine.lastTradePrice() == 100, "trade must set the last price");

    test.expect(engine.cancel(0, 10).failureReason == CancellationFailureReason::InvalidOrderId,
        "invalid cancel order ID must be reported");
    test.expect(engine.cancel(1, 0).failureReason == CancellationFailureReason::InvalidUserId,
        "invalid cancel user ID must be reported");
    test.expect(engine.cancel(999, 10).failureReason == CancellationFailureReason::OrderNotFound,
        "unknown order must be reported");
    test.expect(engine.cancel(1, 99).failureReason == CancellationFailureReason::NotOwner,
        "another user must not cancel the order");
    test.expect(engine.cancel(2, 20).failureReason == CancellationFailureReason::AlreadyFilled,
        "filled order must not be canceled");
    const auto filledDuplicate = engine.submit(request(2, 20, OrderType::Sell, 99, 1));
    test.expect(filledDuplicate.rejectionReason == SubmissionRejectionReason::DuplicateOrderId,
        "filled order ID must never be reusable");

    const auto canceled = engine.cancel(1, 10);
    test.expect(canceled.success && canceled.canceledQuantity == 6,
        "partial order cancel must remove only its remainder");
    test.expect(engine.cancel(1, 10).failureReason == CancellationFailureReason::AlreadyCanceled,
        "second cancel must report an already canceled order");

    const auto order = engine.order(1);
    test.expect(order.has_value(), "canceled order must remain queryable");
    if (order) {
        test.expect(order->status == OrderStatus::Canceled
                && order->originalQuantity == 10
                && order->filledQuantity == 4
                && order->canceledQuantity == 6
                && order->remainingQuantity == 0,
            "canceled order snapshot must preserve fill and cancel quantities");
    }

    test.expect(engine.orderBook().bids.empty() && engine.orderBook().asks.empty(),
        "canceled remainder must leave the book");
    test.expect(engine.lastTradePrice() == 100,
        "cancel must not change the last trade price");

    const auto duplicate = engine.submit(request(1, 10, OrderType::Buy, 101, 1));
    test.expect(duplicate.rejectionReason == SubmissionRejectionReason::DuplicateOrderId,
        "canceled order ID must never be reusable");

    Engine noTradeEngine{405};
    static_cast<void>(noTradeEngine.submit(request(10, 1, OrderType::Buy, 50, 2)));
    static_cast<void>(noTradeEngine.cancel(10, 1));
    test.expect(!noTradeEngine.lastTradePrice().has_value(),
        "non-trading submit and cancel must leave last price empty");
}

void testPriceLevelQuantityLifecycle(TestContext& test)
{
    for (const auto side : {OrderType::Buy, OrderType::Sell}) {
        Engine engine{505};
        const auto opposite = side == OrderType::Buy ? OrderType::Sell : OrderType::Buy;
        const auto expectQuantity = [&test, &engine](
                                        OrderType type,
                                        matching_engine::Quantity expected) {
            const auto book = engine.orderBook();
            const auto& levels = type == OrderType::Buy ? book.bids : book.asks;
            if (expected == 0) {
                test.expect(levels.empty(), "exhausted price level must be removed");
            } else {
                test.expect(levels.size() == 1
                        && levels[0].price == 100
                        && levels[0].quantity == expected,
                    "price level quantity must equal the remaining resting shares");
            }
        };

        test.expect(engine.submit(request(1, 10, side, 100, 5)).accepted,
            "first order must create a price level");
        expectQuantity(side, 5);
        test.expect(engine.submit(request(2, 20, side, 100, 7)).accepted,
            "second order must join the price level");
        test.expect(engine.submit(request(3, 30, side, 100, 9)).accepted,
            "third order must join the price level");
        expectQuantity(side, 21);

        test.expect(engine.cancel(2, 20).canceledQuantity == 7,
            "canceling a middle order must remove its full remainder");
        expectQuantity(side, 14);
        test.expect(engine.cancel(1, 99).failureReason == CancellationFailureReason::NotOwner,
            "unauthorized cancel must fail");
        test.expect(!engine.submit(request(3, 30, side, 100, 9)).accepted,
            "duplicate submission must fail");
        expectQuantity(side, 14);

        const auto partial = engine.submit(request(4, 40, opposite, 100, 3));
        test.expect(partial.filledQuantity == 3, "partial resting fill must trade three shares");
        const auto firstOrder = engine.order(1);
        test.expect(firstOrder.has_value() && firstOrder->remainingQuantity == 2,
            "FIFO priority must survive cancellation of a middle order");
        expectQuantity(side, 11);
        test.expect(engine.cancel(1, 10).canceledQuantity == 2,
            "canceling a partially filled order must subtract only its remainder");
        expectQuantity(side, 9);

        const auto crossing = engine.submit(request(5, 50, opposite, 100, 12));
        test.expect(crossing.filledQuantity == 9 && crossing.remainingQuantity == 3,
            "crossing order must rest only its unmatched remainder");
        expectQuantity(side, 0);
        expectQuantity(opposite, 3);
        test.expect(engine.cancel(5, 50).canceledQuantity == 3,
            "last order cancellation must remove the price level");
        expectQuantity(opposite, 0);

        test.expect(engine.submit(request(6, 60, side, 100, matching_engine::maxOrderQuantity)).accepted,
            "previously exhausted price level must be reusable");
        expectQuantity(side, matching_engine::maxOrderQuantity);
        test.expect(engine.submit(request(7, 70, side, 100, matching_engine::maxOrderQuantity)).accepted,
            "price level must support aggregate quantities beyond one order's limit");
        expectQuantity(side, matching_engine::maxOrderQuantity * 2);
    }
}

void testAmendment(TestContext& test)
{
    using matching_engine::AmendmentFailureReason;
    using matching_engine::AmendmentRequest;
    for (auto side : {OrderType::Buy, OrderType::Sell}) {
        const auto opposite = side == OrderType::Buy ? OrderType::Sell : OrderType::Buy;
        Engine engine{101};
        test.expect(engine.submit(request(1, 10, side, 100, 10)).accepted, "seed original");
        test.expect(engine.submit(request(2, 20, opposite, 100, 3)).accepted, "partial fill");
        test.expect(engine.submit(request(3, 30, side, 100, 4)).accepted, "seed later order");
        const auto reduced = engine.amend({1, 10, 100, 5});
        test.expect(reduced.success && reduced.canceledQuantity == 2 && !reduced.newOrder
            && reduced.order->remainingQuantity == 5 && reduced.order->filledQuantity == 3
            && reduced.order->originalQuantity == 10 && reduced.order->canceledQuantity == 2,
            "reduction must target unfilled remainder and retain fill history");
        const auto increased = engine.amend({1, 10, 100, 8, 4});
        test.expect(increased.success && increased.order->remainingQuantity == 5
            && increased.newOrder->orderId == 4 && increased.newOrder->remainingQuantity == 3
            && increased.canceledQuantity == 0, "only increase delta becomes a new order");
        auto book = engine.orderBook();
        const auto& levels = side == OrderType::Buy ? book.bids : book.asks;
        test.expect(levels.size() == 1 && levels[0].quantity == 12, "amended aggregate quantity");
        const auto trades = engine.submit(request(5, 50, opposite, 100, 10)).trades;
        test.expect(trades.size() == 3, "fill original, intervening order, then increase");
        if (trades.size() == 3) {
            const auto id = [side](const auto& t) { return side == OrderType::Buy ? t.buyOrderId : t.sellOrderId; };
            test.expect(id(trades[0]) == 1 && trades[0].quantity == 5
                && id(trades[1]) == 3 && trades[1].quantity == 4
                && id(trades[2]) == 4 && trades[2].quantity == 1,
                "decrease preserves FIFO and increase receives new FIFO priority");
        }
        const auto zero = engine.amend({4, 10, 100, 0});
        test.expect(zero.success && zero.canceledQuantity == 2
            && zero.order->status == OrderStatus::Canceled, "zero remainder cancels remaining shares");
        test.expect(engine.orderBook().bids.empty() && engine.orderBook().asks.empty(), "no ghost levels");

        Engine replacement{101};
        test.expect(replacement.submit(request(1, 10, side, 100, 7)).accepted, "seed reprice");
        const auto newPrice = side == OrderType::Buy ? 110 : 90;
        test.expect(replacement.submit(request(2, 20, opposite, newPrice, 3)).accepted, "seed matching liquidity");
        const auto moved = replacement.amend({1, 10, newPrice, 6, 3});
        test.expect(moved.success && moved.canceledQuantity == 7
            && moved.order->remainingQuantity == 0 && moved.order->status == OrderStatus::Canceled
            && moved.newOrder->filledQuantity == 3 && moved.newOrder->remainingQuantity == 3
            && moved.trades.size() == 1 && moved.trades[0].executedAt > 0,
            "reprice cancels old remainder and immediately matches new requested quantity");
        test.expect(replacement.lastTradePrice() == newPrice, "reprice updates last trade price");
        test.expect(replacement.cancel(3, 10).canceledQuantity == 3, "new order independently cancelable");

        Engine priority{101};
        test.expect(priority.submit(request(1, 10, side, 100, 2)).accepted, "seed old price");
        test.expect(priority.submit(request(2, 20, side, newPrice, 2)).accepted, "seed destination price");
        test.expect(priority.amend({1, 10, newPrice, 2, 3}).success, "reprice to occupied level");
        const auto fill = priority.submit(request(4, 40, opposite, newPrice, 3));
        test.expect(fill.trades.size() == 2 && priority.order(2)->remainingQuantity == 0
            && priority.order(3)->remainingQuantity == 1, "repriced order joins destination queue tail");
    }

    Engine engine{101};
    test.expect(engine.submit(request(1, 10, OrderType::Buy, 100, 7)).accepted, "seed validation");
    const auto check = [&](AmendmentRequest req, AmendmentFailureReason reason) {
        const auto result = engine.amend(req);
        test.expect(!result.success && result.failureReason == reason && result.trades.empty()
            && !result.order && !result.newOrder && result.canceledQuantity == 0, "amend failure contract");
        test.expect(engine.order(1)->remainingQuantity == 7 && engine.order(1)->canceledQuantity == 0
            && engine.orderBook().bids[0].quantity == 7 && !engine.lastTradePrice(),
            "failed amendment must leave old order and book unchanged");
    };
    check({0, 10, 100, 5}, AmendmentFailureReason::InvalidOrderId);
    check({1, 0, 100, 5}, AmendmentFailureReason::InvalidUserId);
    check({99, 10, 100, 5}, AmendmentFailureReason::OrderNotFound);
    check({1, 99, 100, 5}, AmendmentFailureReason::NotOwner);
    check({1, 10, 0, 5, 2}, AmendmentFailureReason::InvalidPrice);
    check({1, 10, matching_engine::maxPrice + 1, 5, 2}, AmendmentFailureReason::InvalidPrice);
    check({1, 10, 100, -1}, AmendmentFailureReason::InvalidQuantity);
    check({1, 10, 100, matching_engine::maxOrderQuantity + 1, 2}, AmendmentFailureReason::InvalidQuantity);
    check({1, 10, 110, 0, 2}, AmendmentFailureReason::InvalidQuantity);
    check({1, 10, 100, 8}, AmendmentFailureReason::InvalidNewOrderId);
    check({1, 10, 110, 7}, AmendmentFailureReason::InvalidNewOrderId);
    check({1, 10, 110, 7, 0}, AmendmentFailureReason::InvalidNewOrderId);
    check({1, 10, 110, 7, 1}, AmendmentFailureReason::DuplicateOrderId);
    check({1, 10, 100, 5, 2}, AmendmentFailureReason::InvalidNewOrderId);
    test.expect(engine.amend({1, 10, 100, 7}).success, "same quantity is a successful no-op");
    test.expect(engine.submit(request(2, 20, OrderType::Buy, 90, 1)).accepted, "seed used id");
    test.expect(engine.cancel(2, 20).success, "cancel used id");
    check({1, 10, 110, 7, 2}, AmendmentFailureReason::DuplicateOrderId);
    test.expect(engine.amend({2, 20, 90, 2, 3}).failureReason == AmendmentFailureReason::AlreadyCanceled,
        "cannot amend canceled order");
    test.expect(engine.submit(request(3, 30, OrderType::Sell, 100, 7)).accepted, "fill original");
    test.expect(engine.amend({1, 10, 100, 2, 4}).failureReason == AmendmentFailureReason::AlreadyFilled,
        "cannot amend filled order");
}

} // namespace

int main()
{
    TestContext test;
    testAmendment(test);
    testValidationAndIdPolicy(test);
    testBuyPriceTimePriorityAndContinuousMatching(test);
    testSellMatchesHighestBidAtRestingPrices(test);
    testCancellationAndLastPrice(test);
    testPriceLevelQuantityLifecycle(test);

    if (test.failureCount() != 0) {
        std::cerr << test.failureCount() << " test assertion(s) failed\n";
        return 1;
    }

    std::cout << "all matching engine tests passed\n";
    return 0;
}
