// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <optional>
#include <string>

// MongoDB includes
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/document/value.hpp>
#include <bsoncxx/document/view.hpp>

namespace Euclid::Database::Entity::EAM {

    using std::chrono::system_clock;

    /**
     * @brief A code emailed to somebody about to be registered, waiting to be typed back in.
     *
     * @par
     * Belongs to the pair of user ID and address: a code sent to one address says nothing about
     * another, nor about another user at the same one. There is at most one per pair, the last sent.
     */
    struct EmailVerification {

        std::string userId;

        std::string email;

        /// The code as Core::PasswordUtils::Hash() stores it - never the code itself.
        std::string codeHash;

        /// Codes tried against this one so far, right or wrong.
        long attempts = 0;

        system_clock::time_point created;

        /// When the code stops being accepted, and the row is removed by the TTL index.
        system_clock::time_point expiresAt;

        [[nodiscard]] bsoncxx::document::value toDocument() const;

        static EmailVerification fromDocument(const std::optional<bsoncxx::document::view> &document);
    };

}// namespace Euclid::Database::Entity::EAM
