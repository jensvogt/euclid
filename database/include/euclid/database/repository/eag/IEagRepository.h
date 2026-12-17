// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//
// Created by vogje01 on 9/5/26.
//

#pragma once

// C++ includes
#include <optional>
#include <string>
#include <vector>

// Euclid includes
#include <euclid/database/entity/eag/Route.h>
#include <euclid/database/MatchType.h>

namespace Euclid::Database {

    /**
     * @brief Storage for the API gateway's route table.
     *
     * @par
     * Small and read constantly: the gateway re-reads every route on a timer so a change made
     * through the CLI reaches it without anything being restarted, in the same way the manager
     * picks up transfer server and application definitions.
     */
    class IEagRepository {

    public:

        virtual ~IEagRepository() = default;

        /**
         * @brief Inserts a new route or updates the existing one with the same routeId.
         *
         * @par
         * Returns nothing if the route was not stored, rather than handing back the argument. A
         * caller that cannot tell the two apart answers its own caller with a route that looks
         * saved and is not - which is exactly how a write that failed goes unnoticed until
         * somebody looks in the database for it.
         *
         * @param route the route to store.
         * @return the persisted route, or nothing if it could not be stored.
         */
        virtual std::optional<Entity::EAG::Route> upsertRoute(Entity::EAG::Route &route) = 0;

        /**
         * @brief Finds a route by the name it is managed under.
         *
         * @param routeId route name.
         * @return the route, or std::nullopt if there is none.
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAG::Route> findRouteByRouteId(const std::string &accountId, const std::string &nameSpace,
                                                                     const std::string &routeId) const = 0;

        /**
         * @brief Finds a route by its ERN.
         *
         * @param ern Euclid resource name.
         * @return the route, or std::nullopt if there is none.
         */
        [[nodiscard]]
        virtual std::optional<Entity::EAG::Route> findRouteByErn(const std::string &ern) const = 0;

        /**
         * @brief Every route, whether active or not.
         *
         * @par
         * Inactive routes are returned too: the gateway decides what to serve, and a listing that
         * silently omitted them would make a route somebody had disabled look deleted.
         *
         * @param prefix only routes whose *routeId* matches this; empty matches all. By routeId, the
         * name every listing and the RUI's filter box show, so that a filter typed against what is
         * on screen finds it. The path question - what is published under /api, and whether a
         * path is already claimed - is listAllRoutes()'s, which still matches the path.
         * @param matchType how prefix is matched against the routeId; see MatchType
         * @return the routes.
         */
        [[nodiscard]]
        virtual std::vector<Entity::EAG::Route> listRoutes(const std::string &accountId, const std::string &nameSpace,
                                                           const std::string &prefix, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Every route in the installation, whatever account or namespace it belongs to.
         *
         * @par
         * For the gateway, which serves them all: a listener is bound to a namespace and answers
         * on a port of its own, and one gateway process carries every listener - so a route table
         * that saw only one namespace's routes would leave every other port answering 404. Also
         * for the path-claim check, which asks what is published on a path rather than who
         * published it. Nothing that answers for one caller should use this.
         *
         * @param prefix only routes whose path starts with this are returned; empty matches all.
         * @param matchType how prefix is matched against the path; see MatchType
         * @return matching routes.
         */
        [[nodiscard]]
        virtual std::vector<Entity::EAG::Route> listAllRoutes(const std::string &prefix, MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Whether a route of this name exists.
         *
         * @param routeId route name.
         * @return true if it exists.
         */
        [[nodiscard]]
        virtual bool routeExists(const std::string &accountId, const std::string &nameSpace,
                                 const std::string &routeId) const = 0;

        /**
         * @brief Gives a route another name, and the ERN that goes with it, in one write.
         *
         * @par
         * In place rather than as a copy and a delete: there is never a moment with two routes on
         * the path, or none, for the gateway's next refresh to pick up. The unique index on
         * (accountId, namespace, routeId) refuses a name that is taken, by throwing.
         *
         * @return the renamed route, or std::nullopt when there was no route of the old name.
         */
        virtual std::optional<Entity::EAG::Route> renameRoute(const std::string &accountId, const std::string &nameSpace,
                                                              const std::string &routeId, const std::string &newRouteId,
                                                              const std::string &newErn) = 0;

        /**
         * @brief Deletes a route by the name it is managed under.
         *
         * @param routeId route name.
         */
        virtual void deleteRoute(const std::string &accountId, const std::string &nameSpace,
                                 const std::string &routeId) = 0;

        /**
         * @brief Number of routes in a namespace, optionally only those whose routeId matches.
         *
         * @par
         * The same filter as listRoutes(), so a count and the list it describes cannot disagree.
         *
         * @param accountId account the routes belong to
         * @param nameSpace namespace the routes belong to
         * @param prefix search text matched against the routeId; empty counts every route
         * @param matchType how prefix is matched against the routeId; see MatchType
         * @return the count, or -1 when the store could not be read.
         */
        [[nodiscard]]
        virtual long countRoutes(const std::string &accountId, const std::string &nameSpace,
                                 const std::string &prefix = "", MatchType matchType = MatchType::Prefix) const = 0;

        /**
         * @brief Removes every route.
         */
        virtual void clear() = 0;
    };

}// namespace Euclid::Database
