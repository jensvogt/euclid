// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 8/23/26.
//

#pragma once

// Euclid includes
#include <euclid/core/JsonUtils.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::ESM {

    using Json::tag_invoke;

    struct ListObjectsRequest {

        /**
         * @brief Bucket ERN
         */
        std::string bucketErn{};

        /**
         * @brief Bucket name prefix
         */
        std::string prefix{};

        /**
         * @brief How prefix is matched: "prefix", "endsWith", "contains" or "regex"; empty means
         * "prefix". Every type but "regex" takes prefix literally.
         */
        std::string matchType{};

        /**
         * @brief Page size
         */
        long pageSize = 10;

        /**
         * @brief Page index
         */
        long pageIndex = 0;

        /**
         * @brief Sorting columns
         */
        std::string sortColumn = "name";

        /**
         * @brief Sort direction
         */
        std::string sortDirection = "asc";

        /**
         * @brief Whether directory keys are listed too.
         *
         * @par
         * A directory is a zero-byte object whose key ends in "/" (see
         * Database::Entity::ESM::IsDirectoryKey()), so leaving these out by default keeps them
         * out of every listing that only cares about files - the RUI, the CLI, an SDK. A
         * transfer server, which has to show and manage directories, sets this.
         */
        bool includeDirectories = false;

        /**
         * @brief Set to "/" to list one level instead of a whole subtree.
         *
         * @par
         * Without it, @ref prefix is matched against every key in the bucket and the answer is
         * everything beneath it - "USER123/" returns the two hundred thousand objects under it,
         * a page at a time, with no way to tell which of them sit in it and which are further
         * down. With it, @ref prefix names a level: the answer is the objects whose parent is
         * exactly that, and the directories one step below it come back separately as
         * ListObjectsResponse::commonPrefixes.
         *
         * @par
         * Only "/" is accepted. The field exists because that is the convention every S3-style
         * client already speaks, not because another separator would mean anything here: a
         * parent path is what the objects are indexed by, and it is cut at "/".
         */
        std::string delimiter;

        /**
         * @brief Serializes this request to a JSON string
         */
        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }
    };

    BOOST_DESCRIBE_STRUCT(ListObjectsRequest, (), (bucketErn, prefix, matchType, pageSize, pageIndex, sortColumn, sortDirection, includeDirectories, delimiter))

} // namespace Euclid::Dto::ESM