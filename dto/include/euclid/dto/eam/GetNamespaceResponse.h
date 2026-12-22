// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <string>

// Euclid includes
#include <euclid/dto/BaseDto.h>
#include <euclid/dto/eam/model/Namespace.h>
#include <euclid/dto/DescribedJson.h>

namespace Euclid::Dto::EAM {

    using Json::tag_invoke;

    /**
     * @brief One namespace, as list-namespaces describes each of its own.
     *
     * @par
     * The same Namespace model rather than a shape of its own, so that what a listing shows and what
     * this shows cannot drift apart.
     */
    struct GetNamespaceResponse : BaseDto {

        /**
         * @brief The namespace.
         */
        Namespace ns;

        /**
         * @brief Serializes this response to a JSON string
         */
        [[nodiscard]] std::string toJson() const {
            return boost::json::serialize(boost::json::value_from(*this));
        }

    private:

        friend GetNamespaceResponse tag_invoke(boost::json::value_to_tag<GetNamespaceResponse>, boost::json::value const &v) {
            GetNamespaceResponse r;
            static_cast<BaseDto &>(r) = GetMetadata(v);
            r.ns = boost::json::value_to<Namespace>(v.at("namespace"));
            return r;
        }

        friend void tag_invoke(boost::json::value_from_tag, boost::json::value &jv, GetNamespaceResponse const &obj) {
            jv = {
                    {"metadata", boost::json::value_from(static_cast<const BaseDto &>(obj))},
                    {"namespace", boost::json::value_from(obj.ns)},
            };
        }
    };

    // Described as well, though its JSON stays hand-written: the JSON key is "namespace", which no
    // member can be named, and DescribedJson.h writes every member under its own name.
    BOOST_DESCRIBE_STRUCT(GetNamespaceResponse, (BaseDto), (ns))

}// namespace Euclid::Dto::EAM
