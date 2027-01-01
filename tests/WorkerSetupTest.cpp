// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE WorkerSetupTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <string>
#include <vector>

// Worker includes
#include <WorkerSetup.h>

namespace Setup = Euclid::Worker::Setup;

namespace {

    Setup::Request request(const std::string &namespaces) {
        Setup::Request r;
        r.namespaces = Setup::SplitList(namespaces);
        r.accountId = "000000000000";
        r.region = "eu-central-1";
        return r;
    }

    boost::json::object worker(const std::string &rendered) { return boost::json::parse(rendered).at("euclid").at("worker").as_object(); }

}// namespace

BOOST_AUTO_TEST_CASE(splits_a_list_of_namespaces) {
    BOOST_TEST((Setup::SplitList(" dev, int ,,prod ") == std::vector<std::string>{"dev", "int", "prod"}));
    BOOST_TEST(Setup::SplitList("").empty());
    BOOST_TEST(Setup::SplitList(" , ").empty());
}

BOOST_AUTO_TEST_CASE(parses_a_port_range) {
    BOOST_TEST(Setup::ParsePortRange("9000-9999").has_value());
    BOOST_TEST(Setup::ParsePortRange("9000-9999")->first == 9000);
    BOOST_TEST(Setup::ParsePortRange("9000-9999")->second == 9999);
    BOOST_TEST(!Setup::ParsePortRange("9999-9000").has_value());
    BOOST_TEST(!Setup::ParsePortRange("9000").has_value());
    BOOST_TEST(!Setup::ParsePortRange("0-10").has_value());
    BOOST_TEST(!Setup::ParsePortRange("9000-70000").has_value());
    BOOST_TEST(!Setup::ParsePortRange("a-b").has_value());
}

// The first is the package's own service, so that the MSI's euclid-wrk is a worker rather than one
// left waiting beside the ones the setup registered.
BOOST_AUTO_TEST_CASE(the_first_namespace_is_the_packaged_worker) {
    std::vector<Setup::Worker> workers;
    BOOST_TEST(Setup::Plan(request("dev,int,prod"), "etc", "data", workers) == "");
    BOOST_REQUIRE(workers.size() == 3);

    BOOST_TEST(workers[0].serviceName == "euclid-wrk");
    BOOST_TEST(workers[0].configFile == std::filesystem::path("etc") / "euclid-wrk.json");
    BOOST_TEST(workers[0].dataDir == std::filesystem::path("data"));
    BOOST_TEST(workers[0].logPrefix == "euclid-wrk");

    BOOST_TEST(workers[2].serviceName == "euclid-wrk-prod");
    BOOST_TEST(workers[2].configFile == std::filesystem::path("etc") / "euclid-wrk-prod.json");
    BOOST_TEST(workers[2].dataDir == std::filesystem::path("data") / "prod");
    BOOST_TEST(workers[2].logPrefix == "euclid-wrk-prod");
}

BOOST_AUTO_TEST_CASE(splits_the_ports_without_overlap) {
    std::vector<Setup::Worker> workers;
    BOOST_TEST(Setup::Plan(request("dev,int,prod"), "etc", "data", workers) == "");
    BOOST_REQUIRE(workers.size() == 3);
    BOOST_TEST(workers[0].portMin == 9000);
    BOOST_TEST(workers[0].portMax == 9332);
    BOOST_TEST(workers[1].portMin == 9333);
    BOOST_TEST(workers[1].portMax == 9665);
    BOOST_TEST(workers[2].portMin == 9666);
    BOOST_TEST(workers[2].portMax == 9999);

    auto r = request("a,b");
    r.portMin = 9000;
    r.portMax = 9010;
    BOOST_TEST(Setup::Plan(r, "etc", "data", workers) != "");
}

// Every worker offers the whole host less its reserve: without a share each, three would offer
// three hosts' worth.
BOOST_AUTO_TEST_CASE(shares_the_memory_out_when_there_are_several) {
    std::vector<Setup::Worker> workers;

    auto r = request("dev,int,prod");
    r.hostMemoryMb = 65536;
    BOOST_TEST(Setup::Plan(r, "etc", "data", workers) == "");
    const long share = (65536 - 1024) / 3;
    BOOST_TEST(*workers[0].memoryReserveMb == 65536 - share);

    r = request("dev");
    r.hostMemoryMb = 65536;
    BOOST_TEST(Setup::Plan(r, "etc", "data", workers) == "");
    BOOST_TEST(!workers[0].memoryReserveMb.has_value());

    r = request("dev,prod");
    r.hostMemoryMb = 65536;
    r.memoryReserveMb = 2048;
    BOOST_TEST(Setup::Plan(r, "etc", "data", workers) == "");
    BOOST_TEST(*workers[1].memoryReserveMb == 2048);
}

BOOST_AUTO_TEST_CASE(refuses_what_cannot_be_a_worker) {
    std::vector<Setup::Worker> workers;
    BOOST_TEST(Setup::Plan(request(""), "etc", "data", workers) != "");
    BOOST_TEST(Setup::Plan(request("dev,dev"), "etc", "data", workers) != "");
    BOOST_TEST(Setup::Plan(request("dev,a b"), "etc", "data", workers) != "");
    BOOST_TEST(Setup::Plan(request("*,dev"), "etc", "data", workers) != "");
    BOOST_TEST(Setup::Plan(request("*"), "etc", "data", workers) == "");
}

// What the setup does not decide - runtimes, the log directory, the credentials path - is the
// template's or the existing file's, and stays.
BOOST_AUTO_TEST_CASE(renders_over_the_template_and_keeps_the_rest) {
    std::vector<Setup::Worker> workers;
    auto r = request("dev,prod");
    r.endpoint = "https://euclid.example:5566";
    BOOST_TEST(Setup::Plan(r, "etc", "data", workers) == "");

    const auto base = boost::json::parse(R"({"euclid":{"worker":{"endpoint":"https://old:5566","namespace":"","account-id":"",
        "runtimes":{"java":"java.exe"},"credentials":"C:\\etc\\credentials"},"logging":{"dir":"C:\\log","prefix":"euclid-wrk"}}})")
                              .as_object();

    std::string out;
    BOOST_TEST(Setup::Render(r, workers[1], base, out) == "");
    const auto root = boost::json::parse(out);
    const auto settings = worker(out);
    BOOST_TEST(settings.at("endpoint").as_string() == "https://euclid.example:5566");
    BOOST_TEST(settings.at("namespace").as_string() == "prod");
    BOOST_TEST(settings.at("account-id").as_string() == "000000000000");
    BOOST_TEST(settings.at("region").as_string() == "eu-central-1");
    BOOST_TEST(settings.at("http-port-min").as_int64() == 9500);
    BOOST_TEST(settings.at("http-port-max").as_int64() == 9999);
    BOOST_TEST(settings.at("runtimes").at("java").as_string() == "java.exe");
    BOOST_TEST(settings.at("credentials").as_string() == "C:\\etc\\credentials");
    BOOST_TEST(root.at("euclid").at("logging").at("prefix").as_string() == "euclid-wrk-prod");
    BOOST_TEST(root.at("euclid").at("logging").at("dir").as_string() == "C:\\log");

    // An endpoint not given leaves the file's.
    r.endpoint.clear();
    BOOST_TEST(Setup::Render(r, workers[1], base, out) == "");
    BOOST_TEST(worker(out).at("endpoint").as_string() == "https://old:5566");

    // And an empty base is a configuration too.
    BOOST_TEST(Setup::Render(r, workers[0], {}, out) == "");
    BOOST_TEST(worker(out).at("namespace").as_string() == "dev");
}

// The case that happened: a comma missing at the end of a line, reported where the next key starts.
BOOST_AUTO_TEST_CASE(says_where_a_configuration_does_not_parse) {
    std::string error;
    const std::string missingComma = "{\r\n  \"logging\": {\r\n    \"file-count\": 10\r\n    \"application-files\": false\r\n  }\r\n}\r\n";
    BOOST_TEST(!Setup::ParseConfig(missingComma, error).has_value());
    BOOST_TEST(error.starts_with("line 4, column 5: "), error);

    BOOST_TEST(!Setup::ParseConfig("{\"a\": 1", error).has_value());
    BOOST_TEST(error.starts_with("line 1, column "), error);

    BOOST_TEST(!Setup::ParseConfig("[1, 2]", error).has_value());
    BOOST_TEST(error == "not a JSON object");

    const auto parsed = Setup::ParseConfig("{\"euclid\": {}}", error);
    BOOST_TEST(parsed.has_value());
    BOOST_TEST(error == "");
}

BOOST_AUTO_TEST_CASE(refuses_to_overwrite_another_workers_file_unless_forced) {
    std::vector<Setup::Worker> workers;
    auto r = request("dev");
    BOOST_TEST(Setup::Plan(r, "etc", "data", workers) == "");

    std::string out;
    const auto otherNamespace = boost::json::parse(R"({"euclid":{"worker":{"namespace":"prod"}}})").as_object();
    BOOST_TEST(Setup::Render(r, workers[0], otherNamespace, out) != "");

    const auto otherAccount = boost::json::parse(R"({"euclid":{"worker":{"namespace":"dev","account-id":"111111111111"}}})").as_object();
    BOOST_TEST(Setup::Render(r, workers[0], otherAccount, out) != "");

    // Its own, set up before, is simply set up again.
    const auto same = boost::json::parse(R"({"euclid":{"worker":{"namespace":"dev","account-id":"000000000000"}}})").as_object();
    BOOST_TEST(Setup::Render(r, workers[0], same, out) == "");

    r.force = true;
    BOOST_TEST(Setup::Render(r, workers[0], otherNamespace, out) == "");
    BOOST_TEST(worker(out).at("namespace").as_string() == "dev");
}
