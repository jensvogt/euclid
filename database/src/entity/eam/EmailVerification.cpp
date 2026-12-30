// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <euclid/database/entity/eam/EmailVerification.h>

// C++ includes
#include <cstdint>

namespace Euclid::Database::Entity::EAM {

    namespace {
        bsoncxx::types::b_date date(const system_clock::time_point when) {
            return bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch())};
        }
    }// namespace

    bsoncxx::document::value EmailVerification::toDocument() const {
        using bsoncxx::builder::basic::kvp;
        return bsoncxx::builder::basic::make_document(
                kvp("userId", userId),
                kvp("email", email),
                kvp("codeHash", codeHash),
                kvp("attempts", static_cast<std::int64_t>(attempts)),
                kvp("created", date(created)),
                kvp("expiresAt", date(expiresAt)));
    }

    EmailVerification EmailVerification::fromDocument(const std::optional<bsoncxx::document::view> &document) {
        EmailVerification verification;
        if (!document) return verification;
        for (const auto &field: *document) {
            const auto key = field.key();
            if (key == "userId") verification.userId = std::string(field.get_string().value);
            else if (key == "email") verification.email = std::string(field.get_string().value);
            else if (key == "codeHash") verification.codeHash = std::string(field.get_string().value);
            else if (key == "attempts") {
                if (field.type() == bsoncxx::type::k_int64) verification.attempts = static_cast<long>(field.get_int64().value);
                else if (field.type() == bsoncxx::type::k_int32) verification.attempts = field.get_int32().value;
            }
            else if (key == "created") verification.created = system_clock::time_point{field.get_date().value};
            else if (key == "expiresAt") verification.expiresAt = system_clock::time_point{field.get_date().value};
        }
        return verification;
    }

}// namespace Euclid::Database::Entity::EAM
