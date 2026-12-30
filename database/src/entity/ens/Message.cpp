// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 01/06/2023.
//

#include <euclid/database/entity/ens/Message.h>

namespace Euclid::Database::Entity::ENS {

    namespace {
        long getBsonInt(const bsoncxx::document::element &field) {
            if (field.type() == bsoncxx::type::k_int64) return field.get_int64().value;
            if (field.type() == bsoncxx::type::k_int32) return field.get_int32().value;
            return 0;
        }
    }

    bsoncxx::document::value Message::ToDocument() const {

        bsoncxx::builder::basic::document attrsDoc;
        for (const auto &[k, v]: attributes) {
            attrsDoc.append(bsoncxx::builder::basic::kvp(k, v.ToDocument()));
        }

        bsoncxx::builder::basic::document systemAttrsDoc;
        for (const auto &[k, v]: systemAttributes) {
            systemAttrsDoc.append(bsoncxx::builder::basic::kvp(k, v.ToDocument()));
        }

        bsoncxx::builder::basic::document document;
        document.append(
                bsoncxx::builder::basic::kvp("ern", ern),
                bsoncxx::builder::basic::kvp("topicErn", topicErn),
                bsoncxx::builder::basic::kvp("body", body),
                bsoncxx::builder::basic::kvp("size", static_cast<int64_t>(size)),
                bsoncxx::builder::basic::kvp("messageId", messageId),
                bsoncxx::builder::basic::kvp("receiptHandle", receiptHandle),
                bsoncxx::builder::basic::kvp("contentType", contentType),
                bsoncxx::builder::basic::kvp("status", status),
                bsoncxx::builder::basic::kvp("priority", priority),
                bsoncxx::builder::basic::kvp("lastReceived", bsoncxx::types::b_date(lastReceived)),
                bsoncxx::builder::basic::kvp("attributes", attrsDoc.extract()),
                bsoncxx::builder::basic::kvp("systemAttributes", systemAttrsDoc.extract()));

        if (!bucketPriority.empty()) {
            document.append(bsoncxx::builder::basic::kvp("bucketPriority", bucketPriority));
        }

        // Written only when there is one. An unset expiry is the epoch, and a TTL index reading
        // that would delete the message the moment it was stored - so a message that has no expiry
        // has no field, which is also what a message published before retention existed looks like.
        if (expiresAt.time_since_epoch().count() > 0) {
            document.append(bsoncxx::builder::basic::kvp("expiresAt", bsoncxx::types::b_date(expiresAt)));
        }
        return document.extract();
    }

    void Message::FromDocument(const std::optional<bsoncxx::document::view> &document) {
        if (!document) return;
        for (const auto &field: *document) {
            if (const auto key = field.key(); key == "_id") oid = field.get_oid().value.to_string();
            else if (key == "ern") ern = std::string(field.get_string().value);
            else if (key == "topicErn") topicErn = std::string(field.get_string().value);
            else if (key == "body") body = std::string(field.get_string().value);
            else if (key == "size") size = getBsonInt(field);
            else if (key == "messageId") messageId = std::string(field.get_string().value);
            else if (key == "receiptHandle") receiptHandle = std::string(field.get_string().value);
            else if (key == "contentType") contentType = std::string(field.get_string().value);
            else if (key == "status") status = std::string(field.get_string().value);
            else if (key == "priority") priority = std::string(field.get_string().value);
            else if (key == "bucketPriority") bucketPriority = std::string(field.get_string().value);
            else if (key == "lastReceived") lastReceived = system_clock::time_point{field.get_date().value};
            else if (key == "expiresAt") expiresAt = system_clock::time_point{field.get_date().value};
            else if (key == "created") created = system_clock::time_point{field.get_date().value};
            else if (key == "modified") modified = system_clock::time_point{field.get_date().value};
            else if (key == "systemAttributes") {
                for (const auto &attr: field.get_document().view()) {
                    COM::Variant variant;
                    variant.FromDocument(attr.get_document().view());
                    systemAttributes[std::string(attr.key())] = std::move(variant);
                }
            }
            else if (key == "attributes") {
                for (const auto &attr: field.get_document().view()) {
                    COM::Variant variant;
                    variant.FromDocument(attr.get_document().view());
                    attributes[std::string(attr.key())] = std::move(variant);
                }
            }
        }
    }


}// namespace Euclid::Database::Entity::SQS