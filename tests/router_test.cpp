#include "matching_engine/router.hpp"

#include <utility>
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using Tcp = net::ip::tcp;
using Json = nlohmann::json;
using matching_engine::Router;
using matching_engine::RouterConfig;

void expect(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error{message};
    }
}

Json order(std::int64_t id, std::string type = "SELL", int quantity = 2, int price = 10100)
{
    return {
        {"orderId", id}, {"userId", type == "BUY" ? 10 : 20}, {"stockId", 1001},
        {"status", "PENDING"}, {"quantity", quantity}, {"price", price}, {"type", type},
    };
}

Json cancellation(std::int64_t orderId, std::int64_t userId)
{
    return {{"type", "CANCEL_ORDER"}, {"stockId", 1001}, {"orderId", orderId}, {"userId", userId}};
}

class Client final {
public:
    explicit Client(std::uint16_t port)
    {
        ws.next_layer().connect({net::ip::make_address("127.0.0.1"), port});
        ws.handshake("127.0.0.1:" + std::to_string(port), "/");
        ws.text(true);
    }

    void send(const Json& packet) { sendText(packet.dump()); }
    void sendText(const std::string& text) { ws.write(net::buffer(text)); }

    Json receive()
    {
        beast::flat_buffer buffer;
        ws.read(buffer);
        expect(ws.got_text(), "responses must be text frames");
        return Json::parse(beast::buffers_to_string(buffer.data()));
    }

    Json request(const Json& packet)
    {
        send(packet);
        return receive();
    }

    net::io_context context;
    websocket::stream<Tcp::socket> ws{context};
};

void testMatchingAndValidation()
{
    Router router{RouterConfig{.port = 0}};
    router.start();
    expect(router.port() != 0, "port zero must resolve to a bound port");

    // An unfinished handshake must not block accept or other clients' orders.
    net::io_context rawContext;
    Tcp::socket unfinishedHandshake{rawContext};
    unfinishedHandshake.connect({net::ip::make_address("127.0.0.1"), router.port()});
    Client seller{router.port()};
    Client buyer{router.port()};

    auto result = seller.request(order(2001, "SELL", 7));
    expect(result["accepted"] == true && result["status"] == "PENDING"
        && result["engineStatus"] == "OPEN" && result["remainingQuantity"] == 7,
        "sell must rest in the engine");
    const auto beforeExecution = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now()).time_since_epoch().count();
    result = buyer.request(order(1001, "BUY", 3, 10200));
    const auto afterExecution = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now()).time_since_epoch().count();
    expect(result["event"] == "ORDER_RESULT" && result["status"] == "COMPLETE"
        && result["engineStatus"] == "FILLED" && result["filledQuantity"] == 3,
        "buy must fill against another connection's sell");
    expect(result["trades"].size() == 1 && result["trades"][0]["price"] == 10100
        && result["trades"][0]["sellOrderId"] == 2001
        && result["trades"][0]["buyOrderId"] == 1001,
        "response must contain the real engine trade at the resting price");
    const auto& trade = result["trades"][0];
    expect(trade.contains("executedAt") && trade["executedAt"].is_number_integer(),
        "executedAt must be a JSON integer");
    const auto executedAt = trade["executedAt"].get<std::int64_t>();
    expect(executedAt >= beforeExecution && executedAt <= afterExecution,
        "executedAt must be UTC epoch milliseconds at execution");
    expect(!trade.contains("tradeAt"), "tradeAt must not be present in trade JSON");

    result = buyer.request(order(1002, "BUY", 6, 10200));
    expect(result["status"] == "PENDING" && result["engineStatus"] == "PARTIALLY_FILLED"
        && result["filledQuantity"] == 4 && result["remainingQuantity"] == 2,
        "ERD PENDING must retain partial fill details");
    result = buyer.request(order(1001, "BUY"));
    expect(result["accepted"] == false && result["status"].is_null()
        && result["rejectionReason"] == "DUPLICATE_ORDER_ID",
        "duplicate requests must be rejected without another execution");

    auto invalid = order(3000);
    invalid["stockId"] = 9999;
    expect(seller.request(invalid)["code"] == "UNKNOWN_STOCK", "unregistered stock must be rejected");

    for (const auto* text : {"{", "[]", "null", "{}", "true", "{} {}"}) {
        seller.sendText(text);
        expect(seller.receive()["event"] == "ERROR", "malformed or non-order JSON must be rejected");
    }
    for (const auto* field : {"orderId", "userId", "stockId", "quantity", "price", "status", "type"}) {
        invalid = order(3000);
        invalid.erase(field);
        expect(seller.request(invalid)["code"] == "INVALID_ORDER", "missing fields must be rejected");
    }
    for (const auto& value : {Json(1.5), Json("1"), Json(true), Json(nullptr)}) {
        invalid = order(3000);
        invalid["quantity"] = value;
        expect(seller.request(invalid)["code"] == "INVALID_ORDER", "non-integer quantity must be rejected");
    }
    invalid = order(3000);
    invalid["orderId"] = std::numeric_limits<std::uint64_t>::max();
    expect(seller.request(invalid)["code"] == "INVALID_ORDER", "uint64 overflow must not wrap");
    invalid["orderId"] = 1e30;
    expect(seller.request(invalid)["code"] == "INVALID_ORDER", "floating point IDs must be rejected");
    invalid = order(3000);
    invalid["status"] = "COMPLETE";
    expect(seller.request(invalid)["code"] == "INVALID_ORDER", "client cannot submit a completed order");
    invalid = order(3000);
    invalid["type"] = "sell";
    expect(seller.request(invalid)["code"] == "INVALID_ORDER", "type must match the ERD enum");
    invalid = order(3000);
    invalid["extra"] = 1;
    expect(seller.request(invalid)["code"] == "INVALID_ORDER", "unexpected fields must be rejected");
    seller.sendText(std::string(20, '[') + "0" + std::string(20, ']'));
    expect(seller.receive()["code"] == "INVALID_JSON", "excessive nesting must be rejected");

    expect(seller.request(order(3000, "SELL", 0))["rejectionReason"] == "INVALID_QUANTITY",
        "engine validation must still run");
    expect(seller.request(order(3000, "SELL", 2, 20000))["accepted"] == true,
        "a corrected order must work after previous validation failures");
    invalid = order(std::numeric_limits<std::int64_t>::max(), "SELL", 1, 20000);
    expect(seller.request(invalid)["orderId"] == std::numeric_limits<std::int64_t>::max(),
        "int64 IDs must round-trip without precision loss");

    seller.ws.binary(true);
    seller.send(order(4000));
    expect(seller.receive()["code"] == "TEXT_REQUIRED", "binary packets must be rejected");
    seller.ws.text(true);
    seller.ws.ping({});
    const auto fragmented = order(4000, "SELL", 1, 20000).dump();
    const auto split = fragmented.size() / 2;
    seller.ws.write_some(false, net::buffer(fragmented.data(), split));
    seller.ws.write_some(true, net::buffer(fragmented.data() + split, fragmented.size() - split));
    expect(seller.receive()["accepted"] == true, "fragmented messages and ping must be supported");

    // Shutdown must finish with open sockets and an unfinished HTTP upgrade.
    const auto port = router.port();
    router.stop();
    router.stop();
    Router replacement{RouterConfig{.port = port}};
    replacement.start();
    expect(Client{replacement.port()}.request(order(1))["accepted"] == true,
        "stop must release the listener so a new router can bind");
}

void testCancellation()
{
    Router router{RouterConfig{.port = 0}};
    router.start();
    Client seller{router.port()};
    Client buyer{router.port()};
    const Json query{{"type", "GET_CURRENT_PRICE"}, {"stockId", 1001}};

    const auto expectCancellation = [](const Json& result, std::int64_t orderId,
                                       bool success, int quantity, const char* reason) {
        expect(result == Json{
            {"event", "CANCEL_RESULT"}, {"orderId", orderId}, {"stockId", 1001},
            {"success", success}, {"canceledQuantity", quantity}, {"failureReason", reason}},
            "cancellation response fields must match the engine outcome");
    };

    expect(seller.request(order(1, "SELL", 7))["accepted"] == true, "sell must rest before cancel");
    expectCancellation(buyer.request(cancellation(1, 10)), 1, false, 0, "NOT_OWNER");
    const auto filled = buyer.request(order(2, "BUY", 3, 10200));
    expect(filled["filledQuantity"] == 3 && filled["trades"][0]["sellOrderId"] == 1,
        "failed ownership check must leave the resting order intact");

    // Ownership is checked against userId, not the transport connection.
    expectCancellation(buyer.request(cancellation(1, 20)), 1, true, 4, "NONE");
    expect(seller.request(query)["price"] == 10100, "cancel must retain last actual trade price");
    expectCancellation(seller.request(cancellation(1, 20)), 1, false, 0, "ALREADY_CANCELED");
    expectCancellation(buyer.request(cancellation(2, 10)), 2, false, 0, "ALREADY_FILLED");
    expectCancellation(seller.request(cancellation(999, 20)), 999, false, 0, "ORDER_NOT_FOUND");
    expectCancellation(seller.request(cancellation(0, 20)), 0, false, 0, "INVALID_ORDER_ID");
    expectCancellation(seller.request(cancellation(-1, 20)), -1, false, 0, "INVALID_ORDER_ID");
    expectCancellation(seller.request(cancellation(1, 0)), 1, false, 0, "INVALID_USER_ID");
    expectCancellation(seller.request(cancellation(1, -1)), 1, false, 0, "INVALID_USER_ID");

    const auto unmatchedBuy = buyer.request(order(3, "BUY", 1));
    expect(unmatchedBuy["engineStatus"] == "OPEN" && unmatchedBuy["trades"].empty(),
        "canceled ask remainder must not match a later buy");
    expectCancellation(buyer.request(cancellation(3, 10)), 3, true, 1, "NONE");
    expect(seller.request(order(4, "SELL", 1))["engineStatus"] == "OPEN",
        "canceled bid must not match a later sell");
    expectCancellation(seller.request(cancellation(4, 20)), 4, true, 1, "NONE");
    expect(seller.request(order(1))["rejectionReason"] == "DUPLICATE_ORDER_ID",
        "canceled order IDs must not be reusable");

    // submit -> cancel -> counter-order on one connection must execute in that order.
    buyer.send(order(10, "BUY", 2, 9000));
    buyer.send(cancellation(10, 10));
    buyer.send(order(11, "SELL", 2, 9000));
    expect(buyer.receive()["engineStatus"] == "OPEN", "pipelined buy must rest");
    expectCancellation(buyer.receive(), 10, true, 2, "NONE");
    expect(buyer.receive()["engineStatus"] == "OPEN", "pipelined cancel must precede counter-order");
    const auto nextTrade = buyer.request(order(12, "BUY", 1, 9000));
    expect(nextTrade["trades"].size() == 1 && nextTrade["trades"][0]["tradeId"] == 2,
        "cancellations must not generate trades or consume trade IDs");
}

void testCancellationValidation()
{
    Router router{RouterConfig{.port = 0}};
    router.start();
    Client client{router.port()};
    expect(client.request(order(1))["accepted"] == true, "validation test order must rest");
    const auto valid = cancellation(1, 20);
    for (const auto* field : {"stockId", "orderId", "userId"}) {
        for (const auto& value : {Json(1.5), Json("1"), Json(true), Json(nullptr),
                 Json::array(), Json::object(), Json(std::numeric_limits<std::uint64_t>::max())}) {
            auto invalid = valid;
            invalid[field] = value;
            expect(client.request(invalid)["code"] == "INVALID_REQUEST",
                "cancel IDs must be int64 JSON integers");
        }
        auto missing = valid;
        missing.erase(field);
        expect(client.request(missing)["code"] == "INVALID_REQUEST", "cancel IDs are required");
        missing["quantity"] = 1;
        expect(client.request(missing)["code"] == "INVALID_REQUEST",
            "same field count must not bypass required field validation");
    }
    for (const auto* field : {"quantity", "price", "status", "requestId"}) {
        auto invalid = valid;
        invalid[field] = 1;
        expect(client.request(invalid)["code"] == "INVALID_REQUEST",
            "cancel must reject extra fields, including partial-cancel quantities");
    }
    for (const int stockId : {0, -1}) {
        auto invalid = valid;
        invalid["stockId"] = stockId;
        expect(client.request(invalid)["code"] == "INVALID_REQUEST", "stockId must be positive");
    }
    auto unknown = valid;
    unknown["stockId"] = 9999;
    expect(client.request(unknown)["code"] == "UNKNOWN_STOCK", "wrong stock cannot cancel an order");
    auto unknownType = valid;
    unknownType["type"] = "cancel_order";
    expect(client.request(unknownType)["code"] == "INVALID_ORDER", "type matching is case sensitive");
    expect(client.request(valid)["canceledQuantity"] == 2,
        "invalid requests must preserve the order and connection for a later valid cancel");
    expect(client.request(Json{{"type", "GET_CURRENT_PRICE"}, {"stockId", 1001}})["price"].is_null(),
        "cancel before the first trade must keep the price null");

    Router other{RouterConfig{.port = 0, .stockId = 2002}};
    other.start();
    Client otherClient{other.port()};
    auto largeOrder = order(std::numeric_limits<std::int64_t>::max());
    largeOrder["stockId"] = 2002;
    largeOrder["userId"] = std::numeric_limits<std::int64_t>::max();
    expect(otherClient.request(largeOrder)["accepted"] == true, "large IDs must be accepted");
    auto largeCancel = cancellation(std::numeric_limits<std::int64_t>::max(),
        std::numeric_limits<std::int64_t>::max());
    largeCancel["stockId"] = 2002;
    const auto result = otherClient.request(largeCancel);
    expect(result["success"] == true && result["stockId"] == 2002
        && result["orderId"] == std::numeric_limits<std::int64_t>::max(),
        "cancel must honor configured stock and preserve int64 IDs");
}

void testCancellationCompetingWithFill()
{
    Router router{RouterConfig{.port = 0}};
    router.start();
    Client seller{router.port()};
    expect(seller.request(order(1, "SELL", 1))["accepted"] == true, "race test ask must rest");
    auto cancel = std::async(std::launch::async, [&router] {
        Client client{router.port()};
        return client.request(cancellation(1, 20));
    });
    auto buy = std::async(std::launch::async, [&router] {
        Client client{router.port()};
        return client.request(order(2, "BUY", 1));
    });
    const auto canceled = cancel.get();
    const auto bought = buy.get();
    if (canceled["success"] == true) {
        expect(canceled["canceledQuantity"] == 1 && bought["engineStatus"] == "OPEN"
            && bought["trades"].empty(), "cancel-first must leave the incoming buy unfilled");
    } else {
        expect(canceled["failureReason"] == "ALREADY_FILLED" && canceled["canceledQuantity"] == 0
            && bought["engineStatus"] == "FILLED" && bought["trades"].size() == 1,
            "fill-first must reject cancel without canceling already traded quantity");
    }
}

void testCurrentPrice()
{
    Router router{RouterConfig{.port = 0}};
    router.start();
    Client client{router.port()};
    Client peer{router.port()};
    const Json query{{"type", "GET_CURRENT_PRICE"}, {"stockId", 1001}};
    const auto expectPrice = [](const Json& result, const Json& price) {
        expect(result == Json{{"event", "CURRENT_PRICE"}, {"stockId", 1001}, {"price", price}},
            "current price response must contain the stock and last actual trade price");
    };

    expectPrice(client.request(query), nullptr);
    expect(client.request(order(1, "SELL", 2, 10100))["accepted"] == true, "sell must rest");
    expectPrice(client.request(query), nullptr);
    expect(client.request(order(2, "SELL", 3, 10200))["accepted"] == true, "second sell must rest");

    // A pipelined query must observe the entire preceding order.
    client.send(order(3, "BUY", 5, 11000));
    client.send(query);
    const auto result = client.receive();
    expect(result["trades"].size() == 2 && result["trades"][0]["price"] == 10100
        && result["trades"][1]["price"] == 10200, "buy must execute at both resting prices");
    expectPrice(client.receive(), 10200);
    expectPrice(peer.request(query), 10200);

    expect(client.request(order(4, "BUY", 1, 9000))["accepted"] == true, "unmatched buy must rest");
    expectPrice(client.request(query), 10200);
    expect(client.request(order(3, "BUY"))["accepted"] == false, "duplicate must be rejected");
    expectPrice(client.request(query), 10200);

    for (const auto& stockId : {Json(0), Json(-1), Json(1.5), Json("1001"), Json(true),
             Json(nullptr), Json(std::numeric_limits<std::uint64_t>::max())}) {
        auto invalid = query;
        invalid["stockId"] = stockId;
        expect(client.request(invalid)["code"] == "INVALID_REQUEST", "query stockId must be positive int64");
    }
    auto invalid = query;
    invalid.erase("stockId");
    expect(client.request(invalid)["code"] == "INVALID_REQUEST", "query stockId is required");
    invalid = query;
    invalid["price"] = 1;
    expect(client.request(invalid)["code"] == "INVALID_REQUEST", "query extra fields must be rejected");
    invalid = query;
    invalid["stockId"] = 9999;
    expect(client.request(invalid)["code"] == "UNKNOWN_STOCK", "query cannot read another stock");
    invalid = query;
    invalid["type"] = "get_current_price";
    expect(client.request(invalid)["event"] == "ERROR", "request type is case sensitive");
    expectPrice(client.request(query), 10200);

    // Reads must not modify resting orders or consume trade IDs.
    const auto next = peer.request(order(5, "SELL", 1, 9000));
    expect(next["trades"].size() == 1 && next["trades"][0]["tradeId"] == 3
        && next["trades"][0]["buyOrderId"] == 4, "queries must not mutate engine state");
    expectPrice(client.request(query), 9000);

    Router other{RouterConfig{.port = 0, .stockId = 2002}};
    other.start();
    expect(Client{other.port()}.request(Json{{"type", "GET_CURRENT_PRICE"}, {"stockId", 2002}})
        == Json{{"event", "CURRENT_PRICE"}, {"stockId", 2002}, {"price", nullptr}},
        "current price must use configured stock and start without a price");
}

void testOrderingAndConcurrentConnections()
{
    Router router{RouterConfig{.port = 0}};
    router.start();
    Client client{router.port()};
    client.send(order(1));
    client.send(order(2));
    expect(client.receive()["orderId"] == 1 && client.receive()["orderId"] == 2,
        "pipelined requests and replies must preserve per-connection order");
    const auto result = client.request(order(3, "BUY", 4));
    expect(result["trades"].size() == 2 && result["trades"][0]["sellOrderId"] == 1
        && result["trades"][1]["sellOrderId"] == 2,
        "FIFO priority must survive router dispatch");

    const auto sendOrders = [&router](int firstId) {
        Client peer{router.port()};
        for (int index = 0; index < 30; ++index) {
            const auto id = firstId + index;
            const auto response = peer.request(order(id, "SELL", 1, 20000));
            expect(response["accepted"] == true && response["orderId"] == id,
                "concurrent clients must receive their own successful responses");
        }
        return peer.request(order(9999, "SELL", 1, 20000))["accepted"].get<bool>();
    };
    auto first = std::async(std::launch::async, sendOrders, 100);
    auto second = std::async(std::launch::async, sendOrders, 200);
    const bool firstAccepted = first.get();
    const bool secondAccepted = second.get();
    expect(firstAccepted != secondAccepted, "the same ID submitted by two clients must execute only once");
    client.ws.close(websocket::close_code::normal);
}

void testMarketDataStream()
{
    using namespace std::chrono_literals;
    expect(RouterConfig{}.marketDataInterval == 5s, "default snapshot tick must be five seconds");
    Router router{RouterConfig{.port = 0, .marketDataInterval = 25ms}};
    router.start();
    Client feed{router.port()};
    Client orders{router.port()};
    const Json subscribe{{"type", "SUBSCRIBE_ORDER_BOOK"}, {"stockId", 1001}};
    const Json unsubscribe{{"type", "UNSUBSCRIBE_ORDER_BOOK"}, {"stockId", 1001}};
    const Json unsubscribed{{"event", "ORDER_BOOK_UNSUBSCRIBED"}, {"stockId", 1001}};
    expect(feed.request(unsubscribe) == unsubscribed, "a new session can confirm it is unsubscribed");
    auto invalid = subscribe;
    invalid["stockId"] = 2002;
    expect(feed.request(invalid)["code"] == "UNKNOWN_STOCK", "only the configured stock has a feed");
    invalid = subscribe;
    invalid["depth"] = 10;
    expect(feed.request(invalid)["code"] == "INVALID_REQUEST", "subscribe must validate fields");
    const Json subscribed{{"event", "ORDER_BOOK_SUBSCRIBED"}, {"stockId", 1001}};
    expect(feed.request(subscribe) == subscribed, "subscription must be acknowledged first");

    const auto level = [](int price, int quantity) {
        return Json{{"price", price}, {"quantity", quantity}};
    };
    Json book{{"event", "ORDER_BOOK_SNAPSHOT"}, {"stockId", 1001},
        {"bids", Json::array()}, {"asks", Json::array()}};
    // Frames from earlier ticks can already be buffered while orders are being submitted.
    const auto awaitBook = [&book](Client& client) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        do {
            const auto frame = client.receive();
            expect(frame.at("event") == "ORDER_BOOK_SNAPSHOT", "feed must carry snapshot events");
            if (frame == book) {
                return;
            }
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error{"snapshot did not converge to " + book.dump()};
    };
    awaitBook(feed);
    awaitBook(feed); // The timer publishes even without orders.

    for (int i = 0; i < 6; ++i) {
        expect(orders.request(order(10 + i, "BUY", 1, 100 - i)).at("accepted") == true,
            "unsubscribed client must receive only its replies");
        expect(orders.request(order(20 + i, "SELL", 4, 101 + i)).at("accepted") == true,
            "sell level must rest");
        if (i < 5) {
            book["bids"].push_back(level(100 - i, 1));
            book["asks"].push_back(level(101 + i, 4));
        }
    }
    expect(orders.request(order(30, "SELL", 2, 101)).at("accepted") == true,
        "same-price order must rest");
    book["asks"][0] = level(101, 6);
    awaitBook(feed);

    // Consume both orders at 101 and part of the level at 102. The sixth ask moves up.
    expect(orders.request(order(31, "BUY", 7, 102)).at("trades").size() == 3,
        "sweep must generate three fills");
    book["asks"].erase(book["asks"].begin());
    book["asks"][0] = level(102, 3);
    book["asks"].push_back(level(106, 4));
    awaitBook(feed);

    expect(orders.request(cancellation(10, 10)).at("success") == true, "best bid must cancel");
    book["bids"].erase(book["bids"].begin());
    book["bids"].push_back(level(95, 1));
    awaitBook(feed);
    Client peer{router.port()};
    expect(peer.request(subscribe) == subscribed, "a second backend can subscribe independently");
    awaitBook(peer);

    const Json query{{"type", "GET_CURRENT_PRICE"}, {"stockId", 1001}};
    const auto requestOnFeed = [&](const Json& packet) {
        feed.send(packet);
        auto frame = feed.receive();
        while (frame.at("event") == "ORDER_BOOK_SNAPSHOT") {
            expect(frame == book, "snapshots may arrive between a request and its reply");
            frame = feed.receive();
        }
        return frame;
    };
    expect(requestOnFeed(query).at("event") == "CURRENT_PRICE", "subscribed session can query");
    invalid = unsubscribe;
    invalid["stockId"] = 2002;
    expect(requestOnFeed(invalid).at("code") == "UNKNOWN_STOCK", "wrong stock cannot unsubscribe");
    invalid.erase("stockId");
    expect(requestOnFeed(invalid).at("code") == "INVALID_REQUEST", "unsubscribe requires stockId");
    invalid = unsubscribe;
    invalid["depth"] = 5;
    expect(requestOnFeed(invalid).at("code") == "INVALID_REQUEST", "unsubscribe rejects extra fields");
    awaitBook(feed);

    expect(requestOnFeed(unsubscribe) == unsubscribed, "unsubscribe must acknowledge the stock");
    expect(feed.request(order(32, "SELL", 1, 102)).at("accepted") == true,
        "unsubscribed session must still accept orders");
    book["asks"][0] = level(102, 4);
    awaitBook(peer); // A tick with the new order must occur after the acknowledgement.
    expect(feed.request(query).at("event") == "CURRENT_PRICE", "no snapshots may follow unsubscribe");
    expect(feed.request(unsubscribe) == unsubscribed, "repeating unsubscribe must succeed");
    expect(feed.request(subscribe) == subscribed, "same session must be able to subscribe again");
    awaitBook(feed);
    feed.ws.close(websocket::close_code::normal);
    awaitBook(peer);
}

void testLifecycleAndLimits()
{
    Router neverStarted;
    neverStarted.stop();
    bool invalidConfig = false;
    try {
        Router invalid{RouterConfig{.stockId = 0}};
    } catch (const std::invalid_argument&) {
        invalidConfig = true;
    }
    expect(invalidConfig, "invalid engine config must fail before starting threads");
    invalidConfig = false;
    try {
        Router invalid{RouterConfig{.marketDataInterval = std::chrono::milliseconds{0}}};
    } catch (const std::invalid_argument&) {
        invalidConfig = true;
    }
    expect(invalidConfig, "a zero tick must fail before starting threads");

    Router router{RouterConfig{.port = 0, .maxMessageBytes = 1024}};
    router.start();
    bool duplicateStart = false;
    try {
        router.start();
    } catch (const std::logic_error&) {
        duplicateStart = true;
    }
    expect(duplicateStart, "a second start must fail predictably");
    bool bindFailed = false;
    try {
        Router conflict{RouterConfig{.port = router.port()}};
        conflict.start();
    } catch (const boost::system::system_error&) {
        bindFailed = true;
    }
    expect(bindFailed, "bind errors must be reported to the caller");
    Client oversized{router.port()};
    oversized.sendText(std::string(1025, 'x'));
    beast::flat_buffer buffer;
    boost::system::error_code ec;
    oversized.ws.read(buffer, ec);
    expect(ec == websocket::error::closed
        && oversized.ws.reason().code == websocket::close_code::too_big,
        "oversized messages must close with WebSocket code 1009");
    expect(Client{router.port()}.request(order(10))["accepted"] == true,
        "one failed client must not stop the server");

    Router limited{RouterConfig{.port = 0, .maxConnections = 1}};
    limited.start();
    Client active{limited.port()};
    bool limitEnforced = false;
    try {
        Client excess{limited.port()};
    } catch (const boost::system::system_error&) {
        limitEnforced = true;
    }
    expect(limitEnforced, "connection count must be bounded");
    expect(active.request(order(1))["accepted"] == true, "existing connection must remain usable");

    // Stop with a request being processed or a response waiting for its reader.
    active.send(order(2));
    limited.stop();
}

void testAmendment()
{
    Router router{RouterConfig{.port = 0, .marketDataInterval = std::chrono::milliseconds{20}}};
    router.start();
    Client client{router.port()};
    auto req = Json{{"type", "AMEND_ORDER"}, {"stockId", 1001}, {"orderId", 1},
        {"userId", 20}, {"price", 10100}, {"quantity", 5}};
    expect(client.request(order(1, "SELL", 10))["accepted"] == true, "seed amendment");
    expect(client.request(order(2, "BUY", 3))["filledQuantity"] == 3, "partial fill before amendment");
    auto result = client.request(req);
    expect(result["event"] == "AMEND_RESULT" && result["success"] == true
        && result["canceledQuantity"] == 2 && result["order"]["remainingQuantity"] == 5
        && result["order"]["filledQuantity"] == 3 && result["newOrder"].is_null(), "reduce via websocket");
    req["quantity"] = 8;
    result = client.request(req);
    expect(result["failureReason"] == "INVALID_NEW_ORDER_ID" && result["order"].is_null(), "new id required");
    req["newOrderId"] = 3;
    result = client.request(req);
    expect(result["success"] == true && result["order"]["remainingQuantity"] == 5
        && result["newOrder"]["orderId"] == 3 && result["newOrder"]["remainingQuantity"] == 3,
        "increase gets separate order result");
    req["newOrderId"] = 3;
    req["price"] = 10200;
    result = client.request(req);
    expect(result["success"] == false && result["failureReason"] == "DUPLICATE_ORDER_ID", "duplicate reprice fails");
    expect(client.request(order(4, "BUY", 2, 10000))["remainingQuantity"] == 2, "seed crossed reprice");
    req["newOrderId"] = 5;
    req["price"] = 10000;
    req["quantity"] = 4;
    result = client.request(req);
    expect(result["success"] == true && result["canceledQuantity"] == 5
        && result["order"]["engineStatus"] == "CANCELED" && result["order"]["remainingQuantity"] == 0
        && result["newOrder"]["filledQuantity"] == 2 && result["newOrder"]["remainingQuantity"] == 2
        && result["trades"][0]["sellOrderId"] == 5
        && result["trades"][0]["executedAt"].is_number_integer(), "reprice returns execution and both snapshots");
    Client subscriber{router.port()};
    expect(subscriber.request({{"type", "SUBSCRIBE_ORDER_BOOK"}, {"stockId", 1001}})["event"]
        == "ORDER_BOOK_SUBSCRIBED", "subscribe after amendment");
    const auto snapshot = subscriber.receive();
    expect(snapshot["asks"] == Json::array({{{"price", 10000}, {"quantity", 2}},
        {{"price", 10100}, {"quantity", 3}}}), "amend refreshes published aggregate");
    for (const auto* field : {"stockId", "orderId", "userId", "price", "quantity", "newOrderId"}) {
        for (const auto& invalid : {Json(nullptr), Json(true), Json(1.5), Json("1"),
                Json(std::numeric_limits<std::uint64_t>::max())}) {
            auto bad = req;
            bad[field] = invalid;
            expect(client.request(bad)["code"] == "INVALID_REQUEST", "reject non-int64 amendment fields");
        }
    }
    for (const auto* field : {"stockId", "orderId", "userId", "price", "quantity"}) {
        auto bad = req;
        bad.erase(field);
        expect(client.request(bad)["code"] == "INVALID_REQUEST", "reject missing amendment fields");
    }
    auto bad = req;
    bad["extra"] = 1;
    expect(client.request(bad)["code"] == "INVALID_REQUEST", "reject extra amendment fields");
    bad = req;
    bad["stockId"] = 999;
    expect(client.request(bad)["code"] == "UNKNOWN_STOCK", "validate amendment stock");
    req["orderId"] = 5;
    req["userId"] = 99;
    req.erase("newOrderId");
    req["quantity"] = 1;
    expect(client.request(req)["failureReason"] == "NOT_OWNER", "amend validates ownership");
    req["userId"] = 20;
    req["quantity"] = 0;
    result = client.request(req);
    expect(result["success"] == true && result["canceledQuantity"] == 2
        && result["order"]["engineStatus"] == "CANCELED", "zero amendment cancels new order");
    expect(client.request(cancellation(3, 20))["canceledQuantity"] == 3, "increase remains independently cancelable");
    router.stop();
}

} // namespace

int main()
{
    try {
        testAmendment();
        testMatchingAndValidation();
        testCurrentPrice();
        testCancellation();
        testCancellationValidation();
        testCancellationCompetingWithFill();
        testOrderingAndConcurrentConnections();
        testMarketDataStream();
        testLifecycleAndLimits();
        std::cout << "WebSocket router integration tests passed.\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
