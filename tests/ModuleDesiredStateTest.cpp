// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE ModuleDesiredStateTest
#include <boost/test/unit_test.hpp>

#include <string>

#include <euclid/database/entity/emm/Module.h>

using Euclid::Database::Entity::DesiredStateOf;
using Euclid::Database::Entity::Module;
using Euclid::Database::Entity::ModuleState;

// What a module's instances are to be judged against. The case this exists for: EMD on an
// installation whose documents are in MongoDB is meant to be down, and was reported as a module
// that should be running and is not.

namespace {
    Module module(const std::string &name, const bool active = true, const bool desiredStopped = false) {
        Module module;
        module.name = name;
        module.active = active;
        module.desiredStopped = desiredStopped;
        return module;
    }
}// namespace

BOOST_AUTO_TEST_CASE(AnActiveModuleIsMeantToRun) {
    const auto desired = DesiredStateOf(module("ens"), "mongodb");
    BOOST_TEST((desired.state == ModuleState::RUNNING));
    BOOST_TEST(desired.reason.empty());
}

BOOST_AUTO_TEST_CASE(EmdIsMeantToBeDownWhenTheDocumentsAreInMongo) {
    const auto desired = DesiredStateOf(module("emd"), "mongodb");
    BOOST_TEST((desired.state == ModuleState::STOPPED));
    BOOST_TEST(desired.reason == "database-backend");

    // And on the in-process store, which is not a module either.
    BOOST_TEST((DesiredStateOf(module("emd"), "memory").state == ModuleState::STOPPED));
}

BOOST_AUTO_TEST_CASE(EmdIsMeantToRunWhereItHoldsTheStore) {
    BOOST_TEST((DesiredStateOf(module("emd"), "emd").state == ModuleState::RUNNING));
}

BOOST_AUTO_TEST_CASE(SwitchedOffAndStoppedAreSaidApart) {
    BOOST_TEST(DesiredStateOf(module("ens", false), "mongodb").reason == "inactive");
    BOOST_TEST(DesiredStateOf(module("ens", true, true), "mongodb").reason == "stopped");
    // Switched off wins: the configuration is the stronger statement.
    BOOST_TEST(DesiredStateOf(module("emd", false), "mongodb").reason == "inactive");
}
