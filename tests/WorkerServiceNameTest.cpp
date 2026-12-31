// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE WorkerServiceNameTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <string>

// Worker includes
#include <ServiceName.h>

using Euclid::Worker::Service::InvalidNameReason;

BOOST_AUTO_TEST_CASE(accepts_the_packaged_service_and_names_of_its_own) {
    BOOST_TEST(InvalidNameReason("euclid-wrk") == "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-dev") == "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-000000000000-prod") == "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-eu_1.a") == "");
}

// The MSI finds a host's further workers by this prefix; one called anything else would keep
// running the old binary through an upgrade and outlive the product.
BOOST_AUTO_TEST_CASE(refuses_a_name_the_installer_would_not_find) {
    BOOST_TEST(InvalidNameReason("") != "");
    BOOST_TEST(InvalidNameReason("dev") != "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-") != "");
    BOOST_TEST(InvalidNameReason("euclid-wrkdev") != "");
    BOOST_TEST(InvalidNameReason("my-euclid-wrk-dev") != "");
}

BOOST_AUTO_TEST_CASE(refuses_what_a_service_name_cannot_hold) {
    BOOST_TEST(InvalidNameReason("euclid-wrk-a b") != "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-a/b") != "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-a\"b") != "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-" + std::string(245, 'x')) == "");
    BOOST_TEST(InvalidNameReason("euclid-wrk-" + std::string(246, 'x')) != "");
}
