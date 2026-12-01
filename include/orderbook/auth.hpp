#pragma once

// ────────────────────────────────────────────────────────────────────────────
// auth.hpp — Token Authentication & Gateway Session Authorization (Task 9.2)
//
// Replaces trust-the-client UserId with explicit session authentication:
//   - Clients authenticate with a bearer token on connect (`type: "authenticate"`).
//   - Valid token binds the WebSocket Session to an immutable `UserId`.
//   - Unauthenticated sessions can subscribe ONLY to public market data channels.
//   - Order submission, cancellation, modification, and private streams require
//     an authenticated session and strictly enforce `session.user_id`.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/types.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace orderbook {

class AuthManager {
public:
    AuthManager() {
        // Pre-populate standard test/demo user tokens: "tok-<uid>" -> <uid>
        register_token("tok-1", 1);
        register_token("tok-2", 2);
        register_token("tok-100", 100);
        register_token("tok-200", 200);
        register_token("tok-1000", 1000);
    }

    void register_token(std::string token, UserId user_id) {
        if (!token.empty() && user_id != INVALID_USER_ID) {
            tokens_[std::move(token)] = user_id;
        }
    }

    void revoke_token(const std::string& token) {
        tokens_.erase(token);
    }

    std::optional<UserId> authenticate(std::string_view token) const {
        auto it = tokens_.find(std::string(token));
        if (it == tokens_.end()) return std::nullopt;
        return it->second;
    }

    static bool is_public_channel(std::string_view ch) noexcept {
        return ch == "public.bbo" || ch == "public.trades" || ch == "public.depth_l2";
    }

    static bool is_private_channel(std::string_view ch) noexcept {
        return ch.rfind("private.", 0) == 0;
    }

private:
    std::unordered_map<std::string, UserId> tokens_;
};

// Encapsulates per-session authentication & authorization state
class SessionAuth {
public:
    bool is_authenticated() const noexcept { return authenticated_; }
    UserId user_id() const noexcept { return user_id_; }

    bool login(const AuthManager& mgr, std::string_view token) {
        auto uid = mgr.authenticate(token);
        if (!uid.has_value()) return false;
        if (authenticated_ && user_id_ != *uid) {
            // Cannot re-bind an already authenticated session to a different user
            return false;
        }
        user_id_       = *uid;
        authenticated_ = true;
        return true;
    }

    // Returns true if session may subscribe to channel `ch`
    bool can_subscribe(std::string_view ch) const noexcept {
        if (AuthManager::is_public_channel(ch)) return true;
        return authenticated_;
    }

    // Validates that an authenticated session is acting only for itself.
    // If `claimed_user_id` is INVALID_USER_ID (omitted), resolves to `user_id_`.
    // If `claimed_user_id` != `user_id_`, returns std::nullopt (spoofing attempt).
    std::optional<UserId> authorize_user(UserId claimed_user_id) const noexcept {
        if (!authenticated_ || user_id_ == INVALID_USER_ID) return std::nullopt;
        if (claimed_user_id != INVALID_USER_ID && claimed_user_id != user_id_) {
            return std::nullopt;
        }
        return user_id_;
    }

    // Checks if this session is permitted to receive a private message for `target_user`.
    bool can_receive_private(UserId target_user) const noexcept {
        return authenticated_ && user_id_ != INVALID_USER_ID && user_id_ == target_user;
    }

private:
    bool   authenticated_{false};
    UserId user_id_{INVALID_USER_ID};
};

} // namespace orderbook
