// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <algorithm>
#include <string>

namespace Euclid::Worker::Service {

    /**
     * @brief The name the Service Control Manager knows this host's worker by, and what the names of
     *        any further ones begin with.
     *
     * Matches the service the MSI declares (dist/win32/msi/euclid-wrk.wxs), so "--install" and the
     * package produce the same service rather than two that fight over the same binary.
     */
    inline constexpr auto Name = "euclid-wrk";

    /**
     * @brief Why @p name cannot be a worker's service name; empty when it can.
     *
     * "euclid-wrk", or "euclid-wrk-" and a name of its own. The prefix is not a matter of taste: it
     * is how the MSI finds the services it did not install itself, to stop and restart them around an
     * upgrade and to remove them with the product.
     *
     * Not Windows-only, unlike the rest of the service code, so that it can be tested everywhere.
     */
    inline std::string InvalidNameReason(const std::string &name) {

        if (name == Name) return "";

        const std::string prefix = std::string(Name) + "-";
        if (name.size() <= prefix.size() || !name.starts_with(prefix)) {
            return "a worker's service is called '" + std::string(Name) + "' or '" + prefix + "<name>', not '" + name + "'";
        }

        // The Service Control Manager's own limit.
        if (name.size() > 256) return "a service name has at most 256 characters";

        const auto allowed = [](const char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        };
        if (!std::ranges::all_of(name, allowed)) return "'" + name + "' may only contain letters, digits, '-', '_' and '.'";
        return "";
    }

}// namespace Euclid::Worker::Service
