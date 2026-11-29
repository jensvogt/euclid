// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE UserCopyTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

// Euclid includes
#include <euclid/core/ErnUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/repository/eam/MongoEamRepository.h>

using Euclid::Database::MongoEamRepository;
using Euclid::Database::Entity::EAM::AccessKey;
using Euclid::Database::Entity::EAM::Grant;
using Euclid::Database::Entity::EAM::Session;
using Euclid::Database::Entity::EAM::User;
using Euclid::Database::Entity::EAM::UserGroup;

// A copy stands where the original stands - account, region, login switch, grants, groups - and is
// nobody else: its own id, password and email, and none of the original's ways of being the
// original (access keys, federated identity, sessions). These cases hold both halves of that.

namespace {

    constexpr auto kAccount = "000000000000";

    MongoEamRepository freshRepository() {
        Euclid::Database::Database::instance().initializeMemory();
        return MongoEamRepository{};
    }

    User userOf(MongoEamRepository &repository, const std::string &userId, const bool loginEnabled = true) {
        User user;
        user.userId = userId;
        user.accountId = kAccount;
        user.region = "eu-central-1";
        user.ern = Euclid::Core::createEamUserErn(kAccount, userId);
        user.email = userId + "@example.invalid";
        user.password = "hash-of-" + userId;
        user.loginEnabled = loginEnabled;
        user.federatedProvider = "onelogin";
        user.federatedSubject = "subject-" + userId;
        user.accessKeys.push_back(AccessKey{.accessKeyId = "AKIA-" + userId, .secretAccessKey = "secret", .active = true});
        user.sessions.push_back(Session{.createdAt = "2026-11-29T10:00:00Z", .expiresAt = "2026-11-29T11:00:00Z"});
        return repository.upsertUser(user);
    }

    Grant grantOf(const std::string &principal, const std::string &role, const std::vector<std::string> &namespaces) {
        return {.role = role, .principal = principal, .accountId = kAccount, .namespaces = namespaces,
                .resources = {"bucket/file-delivery"}, .granted = std::chrono::system_clock::now(), .grantedBy = "anna"};
    }

    UserGroup groupOf(MongoEamRepository &repository, const std::string &name, const std::vector<std::string> &userIds) {
        UserGroup group;
        group.name = name;
        group.ern = "ern:eam:eu-central-1:000000000000:usergroup:" + name;
        group.accountId = kAccount;
        group.region = "eu-central-1";
        group.userIds = userIds;
        return repository.upsertUserGroup(group);
    }

    bool isMember(const MongoEamRepository &repository, const std::string &group, const std::string &userId) {
        const auto found = repository.findUserGroupByName(group);
        return found.has_value() && std::ranges::contains(found->userIds, userId);
    }

}// namespace

BOOST_AUTO_TEST_CASE(TheCopyStandsWhereTheOriginalStands) {

    auto repository = freshRepository();
    std::ignore = userOf(repository, "jens", false);

    const auto copied = repository.copyUser("jens", "jens2", "hash-of-jens2", "jens2@example.invalid", "admin");
    BOOST_TEST_REQUIRE(copied.has_value());

    const auto stored = repository.findUserByUserId("jens2");
    BOOST_TEST_REQUIRE(stored.has_value());
    BOOST_TEST(stored->accountId == kAccount);
    BOOST_TEST(stored->region == "eu-central-1");
    // Copied as it is, including off: a copy of an application's identity must not become a way in.
    BOOST_TEST(stored->loginEnabled == false);
    // The ERN is the new user's own, built from the original's account and the new id.
    BOOST_TEST(stored->ern == "ern:eam:eu-central-1:000000000000:user:jens2");
}

BOOST_AUTO_TEST_CASE(TheCopyIsNobodyElse) {

    auto repository = freshRepository();
    std::ignore = userOf(repository, "jens");

    std::ignore = repository.copyUser("jens", "jens2", "hash-of-jens2", "jens2@example.invalid", "admin");
    const auto stored = repository.findUserByUserId("jens2");
    BOOST_TEST_REQUIRE(stored.has_value());

    // Its own id, password and email.
    BOOST_TEST(stored->password == "hash-of-jens2");
    BOOST_TEST(stored->email == "jens2@example.invalid");

    // None of the original's ways of being the original: a copied access key would sign as either,
    // a copied federated subject would log the original in as the copy.
    BOOST_TEST(stored->accessKeys.empty());
    BOOST_TEST(stored->federatedProvider.empty());
    BOOST_TEST(stored->federatedSubject.empty());
    BOOST_TEST(stored->sessions.empty());

    // And the original is as it was.
    const auto original = repository.findUserByUserId("jens");
    BOOST_TEST_REQUIRE(original.has_value());
    BOOST_TEST(original->password == "hash-of-jens");
    BOOST_TEST(original->accessKeys.size() == 1U);
}

BOOST_AUTO_TEST_CASE(EveryGrantIsCopiedToTheNewErn) {

    auto repository = freshRepository();
    const auto original = userOf(repository, "jens");
    auto first = grantOf(original.ern, "consumer", {"development"});
    auto second = grantOf(original.ern, "publisher", {"development", "test"});
    std::ignore = repository.addGrant(first);
    std::ignore = repository.addGrant(second);

    const auto copied = repository.copyUser("jens", "jens2", "h", "jens2@example.invalid", "admin");
    BOOST_TEST_REQUIRE(copied.has_value());
    BOOST_TEST(copied->grants == 2L);

    auto grants = repository.findGrantsByPrincipals({copied->user.ern});
    BOOST_TEST_REQUIRE(grants.size() == 2U);
    std::ranges::sort(grants, {}, &Grant::role);
    BOOST_TEST(grants[0].role == "consumer");
    BOOST_TEST(grants[1].role == "publisher");
    // The same scope - a copy with narrower namespaces is not where the original stands.
    BOOST_TEST(grants[1].namespaces == (std::vector<std::string>{"development", "test"}));
    BOOST_TEST(grants[1].resources == (std::vector<std::string>{"bucket/file-delivery"}));
    // Recorded as granted by whoever copied, now - not as something "anna" once did for this user.
    BOOST_TEST(grants[0].grantedBy == "admin");

    // Copied, not moved.
    BOOST_TEST(repository.findGrantsByPrincipals({original.ern}).size() == 2U);
}

BOOST_AUTO_TEST_CASE(TheCopyJoinsTheOriginalsGroupsAndNoOthers) {

    auto repository = freshRepository();
    std::ignore = userOf(repository, "jens");
    std::ignore = userOf(repository, "anna");
    std::ignore = groupOf(repository, "administrator", {"jens"});
    std::ignore = groupOf(repository, "editors", {"anna", "jens"});
    std::ignore = groupOf(repository, "auditors", {"anna"});

    const auto copied = repository.copyUser("jens", "jens2", "h", "jens2@example.invalid", "admin");
    BOOST_TEST_REQUIRE(copied.has_value());
    BOOST_TEST(copied->groups == 2L);

    // The administrator group included: a copy of an administrator is one.
    BOOST_TEST(isMember(repository, "administrator", "jens2"));
    BOOST_TEST(isMember(repository, "editors", "jens2"));
    BOOST_TEST(!isMember(repository, "auditors", "jens2"));

    // The original stays where they were.
    BOOST_TEST(isMember(repository, "administrator", "jens"));
    BOOST_TEST(isMember(repository, "editors", "jens"));
}

BOOST_AUTO_TEST_CASE(CopyingSomebodyWhoIsNotThereWritesNothing) {

    auto repository = freshRepository();
    std::ignore = userOf(repository, "anna");

    BOOST_TEST(!repository.copyUser("jens", "jens2", "h", "jens2@example.invalid", "admin").has_value());
    BOOST_TEST(!repository.userExists("jens2"));
}

// A user group's copy: the same description, members and grants under another name - and the same
// account and region, since the ERN is built from them.

BOOST_AUTO_TEST_CASE(AGroupCopyHasTheSameMembersAndDescription) {

    auto repository = freshRepository();
    auto original = groupOf(repository, "editors", {"anna", "jens"});
    original.description = "Edit the catalogue";
    std::ignore = repository.upsertUserGroup(original);

    const auto copied = repository.copyUserGroup("editors", "editors-2027", "admin");
    BOOST_TEST_REQUIRE(copied.has_value());

    const auto stored = repository.findUserGroupByName("editors-2027");
    BOOST_TEST_REQUIRE(stored.has_value());
    BOOST_TEST(stored->userIds == (std::vector<std::string>{"anna", "jens"}));
    BOOST_TEST(stored->description == "Edit the catalogue");
    BOOST_TEST(stored->accountId == kAccount);
    BOOST_TEST(stored->region == "eu-central-1");
    BOOST_TEST(stored->ern == Euclid::Core::createEamUserGroupErn(kAccount, "editors-2027"));

    // Copied, not moved: the original keeps every member.
    BOOST_TEST(repository.findUserGroupByName("editors")->userIds.size() == 2U);
}

BOOST_AUTO_TEST_CASE(AGroupCopyHoldsTheSameGrants) {

    auto repository = freshRepository();
    const auto original = groupOf(repository, "editors", {"jens"});
    auto grant = grantOf(original.ern, "publisher", {"development", "test"});
    std::ignore = repository.addGrant(grant);

    const auto copied = repository.copyUserGroup("editors", "editors-2027", "admin");
    BOOST_TEST_REQUIRE(copied.has_value());
    BOOST_TEST(copied->grants == 1L);

    // Without this the members would be in a group that gives them nothing.
    const auto grants = repository.findGrantsByPrincipals({copied->group.ern});
    BOOST_TEST_REQUIRE(grants.size() == 1U);
    BOOST_TEST(grants[0].role == "publisher");
    BOOST_TEST(grants[0].namespaces == (std::vector<std::string>{"development", "test"}));
    BOOST_TEST(grants[0].grantedBy == "admin");
    BOOST_TEST(repository.findGrantsByPrincipals({original.ern}).size() == 1U);
}

BOOST_AUTO_TEST_CASE(CopyingAGroupThatIsNotThereWritesNothing) {

    auto repository = freshRepository();

    BOOST_TEST(!repository.copyUserGroup("editors", "editors-2027", "admin").has_value());
    BOOST_TEST(!repository.userGroupExists("editors-2027"));
}
