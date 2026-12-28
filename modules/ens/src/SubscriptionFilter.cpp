// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <cstddef>
#include <exception>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>

// Boost includes
#include <boost/regex.hpp>

// Euclid includes
#include <SubscriptionFilter.h>

#include <euclid/core/LogStream.h>

namespace Euclid::ENS {

    namespace {

        constexpr std::size_t kMaxFilterAttributes = 20;
        constexpr std::size_t kMaxPatternBytes = 1024;

        // Compiled patterns kept at most, over every subscription of the installation.
        constexpr std::size_t kMaxCompiled = 1000;

        // Boost's rather than std::regex. libstdc++'s matcher recurses once per character, so a long
        // attribute value overflows the stack and takes the module down with it, and nothing stops
        // a pattern that backtracks forever. Boost's does not recurse, and throws when a match
        // becomes too expensive.
        //
        // Compiled once and kept: this runs per subscription for every message published.
        std::shared_ptr<const boost::regex> compiled(const std::string &pattern) {
            static std::mutex mutex;
            static std::unordered_map<std::string, std::shared_ptr<const boost::regex> > cache;

            std::lock_guard lock(mutex);
            if (const auto it = cache.find(pattern); it != cache.end()) return it->second;

            auto expression = std::make_shared<const boost::regex>(pattern, boost::regex::perl);
            if (cache.size() >= kMaxCompiled) cache.clear();
            cache.emplace(pattern, expression);
            return expression;
        }

        // An attribute's value as the text a pattern is matched against, or nothing when it has none.
        std::optional<std::string> textOf(const boost::json::value &attribute) {
            const auto *object = attribute.if_object();
            if (object == nullptr) return std::nullopt;
            const auto *type = object->if_contains("type");
            const auto *value = object->if_contains("value");
            if (type == nullptr || !type->is_string() || value == nullptr || type->as_string() == "binary") return std::nullopt;

            if (value->is_string()) return std::string(value->as_string());
            if (value->is_bool()) return value->as_bool() ? "true" : "false";
            if (value->is_int64()) return std::to_string(value->as_int64());
            if (value->is_uint64()) return std::to_string(value->as_uint64());
            if (value->is_double()) {
                // Back to a float first, or 0.1 would read 0.10000000149011612.
                if (type->as_string() == "float") return std::format("{}", static_cast<float>(value->as_double()));
                return std::format("{}", value->as_double());
            }
            return std::nullopt;
        }

    }// namespace

    std::optional<std::string> CheckSubscriptionFilter(const std::map<std::string, std::string> &filter) {
        if (filter.size() > kMaxFilterAttributes) {
            return "A filter names at most " + std::to_string(kMaxFilterAttributes) + " attributes, not " + std::to_string(filter.size());
        }
        for (const auto &[name, pattern]: filter) {
            if (name.empty()) return "A filter's attribute name must not be empty";
            if (pattern.size() > kMaxPatternBytes) {
                return "The filter pattern for attribute " + name + " is longer than " + std::to_string(kMaxPatternBytes) + " bytes";
            }
            try {
                std::ignore = compiled(pattern);
            } catch (const std::exception &e) {
                return "The filter pattern for attribute " + name + " is not a regular expression: " + e.what();
            }
        }
        return std::nullopt;
    }

    bool MatchesFilter(const std::map<std::string, std::string> &filter, const boost::json::object &attributes) {
        for (const auto &[name, pattern]: filter) {
            const auto *attribute = attributes.if_contains(name);
            if (attribute == nullptr) return false;
            const auto text = textOf(*attribute);
            if (!text.has_value()) return false;
            try {
                if (!boost::regex_match(*text, *compiled(pattern))) return false;
            } catch (const std::exception &e) {
                // Too expensive to decide, or a pattern that never passed CheckSubscriptionFilter().
                // Caught here so that one subscription's filter does not cost the others the message.
                log_warning << "ENS filter could not be applied, not delivered, attribute: " << name << ", pattern: " << pattern
                            << ", error: " << e.what();
                return false;
            }
        }
        return true;
    }

    bool WantsMessage(const Database::Entity::ENS::Subscription &subscription, const boost::json::object &attributes) {
        return subscription.isActive() && MatchesFilter(subscription.filter, attributes);
    }

}// namespace Euclid::ENS
