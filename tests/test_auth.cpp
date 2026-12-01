#include <catch2/catch_test_macros.hpp>
#include "orderbook/auth.hpp"
#include "orderbook/engine.hpp"

#include <filesystem>

using namespace orderbook;

TEST_CASE("AuthManager & SessionAuth - Unauthenticated Boundaries", "[auth]") {
    AuthManager mgr;
    SessionAuth session;

    CHECK(!session.is_authenticated());
    CHECK(session.user_id() == INVALID_USER_ID);

    // Unauthenticated session can subscribe ONLY to public channels
    CHECK(session.can_subscribe("public.bbo"));
    CHECK(session.can_subscribe("public.trades"));
    CHECK(session.can_subscribe("public.depth_l2"));
    CHECK(!session.can_subscribe("private.orders"));
    CHECK(!session.can_subscribe("private.fills"));

    // Unauthenticated session cannot authorize any order actions or receive private streams
    CHECK(!session.authorize_user(INVALID_USER_ID).has_value());
    CHECK(!session.authorize_user(100).has_value());
    CHECK(!session.can_receive_private(100));

    // Invalid token rejected
    CHECK(!session.login(mgr, "invalid-token"));
    CHECK(!session.is_authenticated());
}

TEST_CASE("SessionAuth - Token Binding & Spoofing Prevention", "[auth]") {
    AuthManager mgr;
    mgr.register_token("secret-alice", 101);
    mgr.register_token("secret-bob", 202);

    SessionAuth alice;
    REQUIRE(alice.login(mgr, "secret-alice"));
    CHECK(alice.is_authenticated());
    CHECK(alice.user_id() == 101);

    // Cannot re-bind session to another user
    CHECK(!alice.login(mgr, "secret-bob"));
    CHECK(alice.user_id() == 101);

    // Private channel subscription now permitted
    CHECK(alice.can_subscribe("private.orders"));
    CHECK(alice.can_subscribe("private.fills"));

    // Omitted user_id resolves to bound session user; matching user_id succeeds; spoofing fails
    CHECK(alice.authorize_user(INVALID_USER_ID) == 101);
    CHECK(alice.authorize_user(101) == 101);
    CHECK(!alice.authorize_user(202).has_value());

    // Private stream isolation
    CHECK(alice.can_receive_private(101));
    CHECK(!alice.can_receive_private(202));
}

TEST_CASE("Engine Authorization - Cross-User Order Action Rejected", "[auth]") {
    const std::string log_path = "tmp_auth_engine.log";
    std::filesystem::remove(log_path);

    {
        Engine engine(log_path);

        Order o{};
        o.user_id = 101;
        o.client_order_id = 1;
        o.side = Side::Sell;
        o.type = OrderType::Limit;
        o.price = 105;
        o.quantity = 10;
        o.tif = TimeInForce::GTC;

        auto res = engine.add(o);
        REQUIRE(res.accepted);
        REQUIRE(engine.book().order_count() == 1);

        // User 202 attempts to cancel User 101's order -> Unauthorized
        auto cancel_res = engine.cancel(1, 202);
        CHECK(!cancel_res.accepted);
        CHECK(cancel_res.reason == RejectReason::Unauthorized);
        CHECK(engine.book().order_count() == 1);

        // User 202 attempts to modify User 101's order -> Unauthorized
        auto mod_res = engine.modify(1, 100, 5, 202);
        CHECK(!mod_res.accepted);
        CHECK(mod_res.reason == RejectReason::Unauthorized);
        CHECK(engine.book().find(1)->price == 105);

        // Owning user 101 can cancel
        auto ok_cancel = engine.cancel(1, 101);
        CHECK(ok_cancel.accepted);
        CHECK(engine.book().order_count() == 0);
    }
    std::filesystem::remove(log_path);
}
