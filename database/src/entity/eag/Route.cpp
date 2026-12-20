// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 9/5/26.
//

// C++ includes
#include <cstdint>

// MongoDB includes
#include <bsoncxx/builder/basic/array.hpp>

// Euclid includes
#include <euclid/database/entity/eag/Route.h>

namespace Euclid::Database::Entity::EAG {

    bsoncxx::document::value Route::toDocument() const {

        bsoncxx::builder::basic::array methodArray;
        for (const auto &method: methods) methodArray.append(method);

        bsoncxx::builder::basic::array sourceArray;
        for (const auto &source: allowedSources) sourceArray.append(source);

        bsoncxx::builder::basic::array contentTypeArray;
        for (const auto &contentType: upload.contentTypes) contentTypeArray.append(contentType);

        // Written for every route, not only for uploads: a stored document whose shape depends on
        // a field's value is one a reader has to branch on, and the cost of five empty fields on a
        // proxy route is nothing next to that.
        auto uploadDocument = bsoncxx::builder::basic::make_document(
                bsoncxx::builder::basic::kvp("bucket", upload.bucket),
                bsoncxx::builder::basic::kvp("keyPrefix", upload.keyPrefix),
                // Cast rather than passed as the long they are declared: bsoncxx overloads append()
                // on std::int32_t and std::int64_t, and on macOS int64_t is long long, so a long is
                // an exact match for neither and both overloads are viable. It compiles on Linux
                // only because int64_t is long there. Same reason as MonitoringData's "samples".
                bsoncxx::builder::basic::kvp("maxBytes", static_cast<std::int64_t>(upload.maxBytes)),
                bsoncxx::builder::basic::kvp("partSize", static_cast<std::int64_t>(upload.partSize)),
                bsoncxx::builder::basic::kvp("contentTypes", contentTypeArray));

        return bsoncxx::builder::basic::make_document(
                bsoncxx::builder::basic::kvp("routeId", routeId),
                bsoncxx::builder::basic::kvp("type", RouteTypeToString(type)),
                bsoncxx::builder::basic::kvp("upload", uploadDocument),
                bsoncxx::builder::basic::kvp("ern", ern),
                bsoncxx::builder::basic::kvp("accountId", accountId),
                bsoncxx::builder::basic::kvp("region", region),
                bsoncxx::builder::basic::kvp("namespace", nameSpace),
                bsoncxx::builder::basic::kvp("path", path),
                bsoncxx::builder::basic::kvp("applicationId", applicationId),
                bsoncxx::builder::basic::kvp("moduleTarget", moduleTarget),
                bsoncxx::builder::basic::kvp("moduleAction", moduleAction),
                bsoncxx::builder::basic::kvp("methods", methodArray),
                bsoncxx::builder::basic::kvp("allowedSources", sourceArray),
                bsoncxx::builder::basic::kvp("authentication", RouteAuthenticationToString(authentication)),
                bsoncxx::builder::basic::kvp("timeout", static_cast<std::int64_t>(timeout)),
                bsoncxx::builder::basic::kvp("active", active),
                bsoncxx::builder::basic::kvp("created", bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(created.time_since_epoch())}),
                bsoncxx::builder::basic::kvp("modified", bsoncxx::types::b_date{std::chrono::duration_cast<std::chrono::milliseconds>(modified.time_since_epoch())}));
    }

    Route Route::fromDocument(const std::optional<bsoncxx::document::view> &doc) {
        if (!doc) return {};

        Route route;
        for (const auto &field: *doc) {
            if (const auto key = field.key(); key == "routeId") route.routeId = std::string(field.get_string().value);
            else if (key == "ern") route.ern = std::string(field.get_string().value);
            else if (key == "accountId") route.accountId = std::string(field.get_string().value);
            else if (key == "region") route.region = std::string(field.get_string().value);
            else if (key == "namespace") route.nameSpace = std::string(field.get_string().value);
            else if (key == "path") route.path = std::string(field.get_string().value);
            else if (key == "applicationId") route.applicationId = std::string(field.get_string().value);
            else if (key == "moduleTarget") route.moduleTarget = std::string(field.get_string().value);
            else if (key == "moduleAction") route.moduleAction = std::string(field.get_string().value);
            else if (key == "methods") {
                for (const auto &method: field.get_array().value) {
                    route.methods.emplace_back(method.get_string().value);
                }
            }
            // Absent on every route written before it existed: empty, which admits everybody - what
            // those routes have always done.
            else if (key == "allowedSources") {
                for (const auto &source: field.get_array().value) {
                    route.allowedSources.emplace_back(source.get_string().value);
                }
            }
            else if (key == "type") {
                // A stored value nobody can parse falls back to PROXY - see RouteTypeFromString.
                // That fails safe: such a route names no application and no module, so it finds no
                // backend and answers 503 rather than becoming an upload endpoint by accident.
                route.type = RouteTypeFromString(std::string(field.get_string().value)).value_or(RouteType::PROXY);
            }
            else if (key == "upload") {
                for (const auto &uploadField: field.get_document().value) {
                    if (const auto uploadKey = uploadField.key(); uploadKey == "bucket") route.upload.bucket = std::string(uploadField.get_string().value);
                    else if (uploadKey == "keyPrefix") route.upload.keyPrefix = std::string(uploadField.get_string().value);
                    else if (uploadKey == "maxBytes") route.upload.maxBytes = uploadField.get_int64().value;
                    else if (uploadKey == "partSize") route.upload.partSize = uploadField.get_int64().value;
                    else if (uploadKey == "contentTypes") {
                        for (const auto &contentType: uploadField.get_array().value) {
                            route.upload.contentTypes.emplace_back(contentType.get_string().value);
                        }
                    }
                }
            }
            else if (key == "authentication") {
                // A stored value nobody can parse falls back to NONE - see
                // RouteAuthenticationFromString. Refusing to load the route instead would take a
                // working path offline over a byte in the database.
                route.authentication = RouteAuthenticationFromString(std::string(field.get_string().value)).value_or(RouteAuthentication::NONE);
            }
            // Absent on every route written before it existed, which then keeps the default of 0 -
            // the gateway's own timeout, which is what those routes have always had.
            else if (key == "timeout") {
                if (field.type() == bsoncxx::type::k_int64) route.timeout = static_cast<long>(field.get_int64().value);
                else if (field.type() == bsoncxx::type::k_int32) route.timeout = field.get_int32().value;
            }
            else if (key == "active") route.active = field.get_bool().value;
            else if (key == "created") route.created = std::chrono::system_clock::time_point{field.get_date().value};
            else if (key == "modified") route.modified = std::chrono::system_clock::time_point{field.get_date().value};
            else if (key == "_id") route.oid = field.get_oid().value.to_string();
        }
        return route;
    }

}// namespace Euclid::Database::Entity::EAG
