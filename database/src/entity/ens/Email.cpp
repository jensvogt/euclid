// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <euclid/database/entity/ens/Email.h>

namespace Euclid::Database::Entity::ENS {

    namespace {
        bsoncxx::types::b_date date(const system_clock::time_point when) {
            return bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch())};
        }
    }// namespace

    bsoncxx::document::value Email::toDocument() const {
        using bsoncxx::builder::basic::kvp;

        bsoncxx::builder::basic::document document;
        document.append(kvp("emailId", emailId),
                        kvp("region", region),
                        kvp("accountId", accountId),
                        kvp("namespace", nameSpace),
                        kvp("topicErn", topicErn),
                        kvp("messageId", messageId),
                        kvp("subscriptionErn", subscriptionErn),
                        kvp("recipient", recipient),
                        kvp("subject", subject),
                        kvp("body", body),
                        kvp("status", status),
                        kvp("attempts", static_cast<std::int64_t>(attempts)),
                        kvp("nextAttemptAt", date(nextAttemptAt)),
                        kvp("lastError", lastError),
                        kvp("created", date(created)));
        if (expireAt.has_value()) document.append(kvp("expireAt", date(*expireAt)));
        return document.extract();
    }

    Email Email::fromDocument(const std::optional<bsoncxx::document::view> &document) {
        if (!document) return {};

        Email email;
        for (const auto &field: *document) {
            const auto key = field.key();
            if (key == "_id" && field.type() == bsoncxx::type::k_oid) email.oid = field.get_oid().value.to_string();
            else if (field.type() == bsoncxx::type::k_string) {
                const std::string value(field.get_string().value);
                if (key == "emailId") email.emailId = value;
                else if (key == "region") email.region = value;
                else if (key == "accountId") email.accountId = value;
                else if (key == "namespace") email.nameSpace = value;
                else if (key == "topicErn") email.topicErn = value;
                else if (key == "messageId") email.messageId = value;
                else if (key == "subscriptionErn") email.subscriptionErn = value;
                else if (key == "recipient") email.recipient = value;
                else if (key == "subject") email.subject = value;
                else if (key == "body") email.body = value;
                else if (key == "status") email.status = value;
                else if (key == "lastError") email.lastError = value;
            } else if (field.type() == bsoncxx::type::k_date) {
                const system_clock::time_point value{field.get_date().value};
                if (key == "nextAttemptAt") email.nextAttemptAt = value;
                else if (key == "expireAt") email.expireAt = value;
                else if (key == "created") email.created = value;
            } else if (key == "attempts") {
                if (field.type() == bsoncxx::type::k_int64) email.attempts = static_cast<long>(field.get_int64().value);
                else if (field.type() == bsoncxx::type::k_int32) email.attempts = field.get_int32().value;
            }
        }
        return email;
    }

}// namespace Euclid::Database::Entity::ENS
