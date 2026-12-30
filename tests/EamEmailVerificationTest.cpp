// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EamEmailVerificationTest
#include <boost/test/unit_test.hpp>

// C++ includes
#include <chrono>
#include <filesystem>
#include <random>
#include <regex>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

// Boost includes
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

// Euclid includes
#include <BasicAuthenticator.h>
#include <EamServer.h>
#include <EmailVerification.h>
#include <TransferAuthenticator.h>
#include <euclid/core/Configuration.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/JwtUtils.h>
#include <euclid/database/Database.h>
#include <euclid/database/RepositoryFactory.h>
#include <euclid/database/entity/ead/AuditEvent.h>

// Registering a user on an installation that verifies email addresses: a code goes out by email, and
// the first login - or register, given one sent beforehand - takes it once. The rules are tested with
// a stand-in for the mail server, and the actions through EAM's socket with a scripted one on loopback.

namespace {

    namespace http = boost::beast::http;
    namespace net = boost::asio;
    using namespace Euclid;
    using boost::json::object;
    using EAM::CheckCodeResult;
    using EAM::SendCodeResult;

    constexpr auto kJwtSecret = "test-jwt-secret-at-least-32-bytes-long-for-hs256";
    constexpr auto kAccount = "000000000000";
    constexpr auto kRegion = "eu-central-1";
    constexpr auto kEmail = "jane@example.com";

    std::string codeIn(const std::string &body) {
        std::smatch match;
        BOOST_REQUIRE(std::regex_search(body, match, std::regex("Verification code: ([0-9]+)\r?\n")));
        return match[1].str();
    }

    // A code that is not the given one.
    std::string otherThan(std::string code) {
        code[0] = code[0] == '9' ? '0' : static_cast<char>(code[0] + 1);
        return code;
    }

    EAM::EmailVerificationSettings settings() {
        EAM::EmailVerificationSettings settings;
        settings.enabled = true;
        settings.maxAttempts = 3;
        return settings;
    }

    struct Codes {
        Codes() { Database::Database::instance().initializeMemory(); }

        std::vector<Core::EmailMessage> sent;

        SendCodeResult send(const EAM::EmailVerificationSettings &with = settings(), const std::string &userId = "jane") {
            return EAM::SendVerificationCode(with, userId, kEmail, [this](const Core::SmtpOptions &, const Core::EmailMessage &message) { sent.push_back(message); });
        }

        static CheckCodeResult check(const std::string &code, const std::string &userId = "jane", const std::string &email = kEmail) {
            return EAM::CheckVerificationCode(settings(), userId, email, code);
        }
    };

    // Takes one email and keeps its body.
    class MailServer {

    public:

        MailServer() : _acceptor(_ioc, net::ip::tcp::endpoint(net::ip::address_v4::loopback(), 0)), _port(_acceptor.local_endpoint().port()), _thread([this] { serve(); }) {}

        ~MailServer() {
            // Wakes an accept nobody came to.
            boost::system::error_code ignored;
            net::io_context ioc;
            net::ip::tcp::socket socket(ioc);
            socket.connect({net::ip::address_v4::loopback(), _port}, ignored);
            socket.close(ignored);
            if (_thread.joinable()) _thread.join();
        }

        [[nodiscard]] long port() const { return _port; }

        // The email's body, once it has been taken.
        std::string body() {
            _thread.join();
            auto encoded = _data.substr(_data.find("\r\n\r\n") + 4);
            std::erase_if(encoded, [](const char c) { return c == '\r' || c == '\n'; });
            return Core::CryptoUtils::Base64Decode(encoded);
        }

    private:

        void serve() {
            boost::system::error_code ec;
            net::ip::tcp::socket socket(_ioc);
            _acceptor.accept(socket, ec);
            std::string in;
            bool inData = false;
            const auto say = [&](const std::string &reply) { net::write(socket, net::buffer(reply + "\r\n"), ec); };
            say("220 fake.test ESMTP");
            while (!ec) {
                const auto n = net::read_until(socket, net::dynamic_buffer(in), "\r\n", ec);
                if (ec) return;
                const auto line = in.substr(0, n - 2);
                in.erase(0, n);
                if (inData) {
                    if (line == ".") {
                        inData = false;
                        say("250 OK");
                    } else {
                        _data += line + "\r\n";
                    }
                } else if (line == "DATA") {
                    inData = true;
                    say("354 go ahead");
                } else if (line == "QUIT") {
                    say("221 bye");
                    return;
                } else {
                    say("250 OK");
                }
            }
        }

        net::io_context _ioc;
        net::ip::tcp::acceptor _acceptor;
        unsigned short _port;
        std::string _data;
        std::thread _thread;
    };

    std::filesystem::path socketPath() {
        static const auto dir = std::filesystem::temp_directory_path() / ("euclid-eam-verify-test-" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(dir);
        return dir / "eam.sock";
    }

    void configure(const std::string &name, const auto &value) {
        Core::Configuration::instance().set("euclid.modules." + name, value);
    }

    struct Answer {
        unsigned status;
        object body;
    };

    Answer call(const std::string &action, const object &body, const std::string &as = "admin") {
        http::request<http::string_body> req(http::verb::post, "/", 11);
        if (!as.empty()) {
            req.set(http::field::authorization, "Bearer " + Core::JwtUtils::CreateToken(as, kJwtSecret));
            req.set("x-euclid-user-id", as);
        }
        req.set("x-euclid-target", "eam");
        req.set("x-euclid-action", action);
        req.set("x-euclid-account-id", kAccount);
        req.body() = boost::json::serialize(body);
        req.prepare_payload();

        net::io_context ioc;
        net::local::stream_protocol::socket socket(ioc);
        socket.connect(net::local::stream_protocol::endpoint(socketPath().string()));
        http::write(socket, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(socket, buffer, res);

        boost::system::error_code ec;
        const auto parsed = boost::json::parse(res.body(), ec);
        return {res.result_int(), !ec && parsed.is_object() ? parsed.as_object() : object{}};
    }

    object registration(const std::string &userId, const std::string &email, const std::string &code = {}) {
        object body{{"userId", userId}, {"password", "a-password"}, {"email", email}, {"accountId", kAccount}, {"region", kRegion}};
        if (!code.empty()) body["verificationCode"] = code;
        return body;
    }

    bool exists(const std::string &userId) {
        return Database::RepositoryFactory::instance().eamRepository()->userExists(userId);
    }

    // A running EAM, verification on, and the first account registered - which takes no code.
    struct Server {
        Server() {
            configure("eam.jwt-secret", std::string(kJwtSecret));
            configure("eam.email-verification.enabled", true);
            configure("ens.smtp.host", std::string("127.0.0.1"));
            configure("ens.smtp.from", std::string("euclid@example.com"));
            configure("ens.smtp.timeout", 5L);
            Database::Database::instance().initializeMemory();
            static auto *server = [] {
                auto *created = new EAM::EamServer(socketPath().string(), 2);
                created->start();
                return created;
            }();
            std::ignore = server;
            Database::WireAuthorizationLookup();
            BOOST_REQUIRE_EQUAL(call("register", registration("admin", "admin@example.com"), "").status, 201U);
        }

        // Has a code sent to kEmail for jane, and reads it out of the email.
        static std::string sendCode() {
            MailServer mail;
            configure("ens.smtp.port", mail.port());
            const auto answer = call("send-registration-code", {{"userId", "jane"}, {"email", kEmail}});
            BOOST_REQUIRE_EQUAL(answer.status, 200U);
            BOOST_TEST(answer.body.at("expiresIn").as_int64() == 600);
            const auto code = codeIn(mail.body());
            BOOST_TEST(boost::json::serialize(answer.body).find(code) == std::string::npos);
            return code;
        }

        // Registers jane without a code, and reads the one she is sent out of the email.
        static std::string registerUnverified() {
            MailServer mail;
            configure("ens.smtp.port", mail.port());
            BOOST_REQUIRE_EQUAL(call("register", registration("jane", kEmail)).status, 201U);
            return codeIn(mail.body());
        }
    };

    Answer login(const std::string &code = {}, const std::string &password = "a-password", const std::string &userId = "jane") {
        object body{{"userId", userId}, {"password", password}};
        if (!code.empty()) body["verificationCode"] = code;
        return call("login", body, "");
    }

    Database::Entity::EAM::User stored(const std::string &userId = "jane") {
        const auto user = Database::RepositoryFactory::instance().eamRepository()->findUserByUserId(userId);
        BOOST_REQUIRE(user.has_value());
        return *user;
    }

    // Whether jane's password lets her in anywhere but through eam login.
    bool basicLetsIn() {
        return EAG::BasicAuthenticator(0).Verify("Basic " + Core::CryptoUtils::Base64Encode("jane:a-password")).has_value();
    }

    bool transferLetsIn() {
        Database::Entity::ETS::TransferServer server;
        server.serverId = "incoming";
        server.userIds = {"jane"};
        return Transfer::TransferAuthenticator(server).Authenticate("jane", "a-password").has_value();
    }

}// namespace

// ── The code ────────────────────────────────────────────────────────────────

BOOST_FIXTURE_TEST_CASE(ACodeHasEightDigitsAndIsStoredOnlyHashed, Codes) {
    BOOST_TEST((send() == SendCodeResult::SENT));
    BOOST_TEST_REQUIRE(sent.size() == 1U);
    BOOST_TEST(sent.front().to == std::vector<std::string>{kEmail});
    const auto code = codeIn(sent.front().body);
    BOOST_TEST(code.size() == 8U);
    BOOST_TEST(sent.front().subject.find(code) == std::string::npos);

    const auto stored = Database::RepositoryFactory::instance().eamRepository()->findEmailVerification("jane", kEmail);
    BOOST_TEST_REQUIRE(stored.has_value());
    BOOST_TEST(stored->codeHash.find(code) == std::string::npos);
}

BOOST_FIXTURE_TEST_CASE(ACodeIsGoodForOneUse, Codes) {
    std::ignore = send();
    const auto code = codeIn(sent.front().body);
    BOOST_TEST((check(otherThan(code)) == CheckCodeResult::WRONG));
    BOOST_TEST((check(code) == CheckCodeResult::VERIFIED));
    BOOST_TEST((check(code) == CheckCodeResult::NO_CODE));
}

BOOST_FIXTURE_TEST_CASE(ACodeBelongsToOneUserAndOneAddress, Codes) {
    std::ignore = send();
    const auto code = codeIn(sent.front().body);
    BOOST_TEST((check(code, "john") == CheckCodeResult::NO_CODE));
    BOOST_TEST((check(code, "jane", "jane@example.org") == CheckCodeResult::NO_CODE));
    BOOST_TEST((check(code) == CheckCodeResult::VERIFIED));
}

BOOST_FIXTURE_TEST_CASE(TooManyWrongCodesUseItUp, Codes) {
    std::ignore = send();
    const auto code = codeIn(sent.front().body);
    BOOST_TEST((check(otherThan(code)) == CheckCodeResult::WRONG));
    BOOST_TEST((check(otherThan(code)) == CheckCodeResult::WRONG));
    BOOST_TEST((check(otherThan(code)) == CheckCodeResult::NO_CODE));
    BOOST_TEST((check(code) == CheckCodeResult::NO_CODE));
}

BOOST_FIXTURE_TEST_CASE(AnExpiredCodeIsNotAccepted, Codes) {
    auto expired = settings();
    expired.codeTtl = std::chrono::seconds(-1);
    std::ignore = send(expired);
    BOOST_TEST((check(codeIn(sent.front().body)) == CheckCodeResult::NO_CODE));
}

BOOST_FIXTURE_TEST_CASE(AnotherCodeReplacesTheFirstButNotAtOnce, Codes) {
    std::ignore = send();
    BOOST_TEST((send() == SendCodeResult::TOO_SOON));
    BOOST_TEST(sent.size() == 1U);

    auto patient = settings();
    patient.resendInterval = std::chrono::seconds(0);
    BOOST_TEST((check(otherThan(codeIn(sent.front().body))) == CheckCodeResult::WRONG));
    BOOST_TEST((send(patient) == SendCodeResult::SENT));
    BOOST_TEST_REQUIRE(sent.size() == 2U);

    // With attempts of its own, too.
    const auto stored = Database::RepositoryFactory::instance().eamRepository()->findEmailVerification("jane", kEmail);
    BOOST_TEST(stored->attempts == 0);
    BOOST_TEST((check(codeIn(sent.back().body)) == CheckCodeResult::VERIFIED));
}

BOOST_FIXTURE_TEST_CASE(ACodeThatCouldNotBeSentLeavesNothingBehind, Codes) {
    const auto refuse = [](const Core::SmtpOptions &, const Core::EmailMessage &) { throw Core::SmtpError("refused", true, 550); };
    BOOST_CHECK_THROW(EAM::SendVerificationCode(settings(), "jane", kEmail, refuse), Core::SmtpError);
    BOOST_TEST((send() == SendCodeResult::SENT));
}

BOOST_AUTO_TEST_CASE(OnlyAddressesThatCanExistAreVerified) {
    BOOST_TEST(EAM::NeedsEmailVerification(settings(), kEmail));
    BOOST_TEST(EAM::NeedsEmailVerification(settings(), "x@invalid.example.com"));
    BOOST_TEST(EAM::NeedsEmailVerification(settings(), "x@notinvalid"));
    BOOST_TEST(EAM::NeedsEmailVerification(settings(), ""));
    BOOST_TEST(!EAM::NeedsEmailVerification(settings(), "wrk-1@example.invalid"));
    BOOST_TEST(!EAM::NeedsEmailVerification(EAM::EmailVerificationSettings{}, kEmail));
}

BOOST_AUTO_TEST_CASE(TheAuditTrailDoesNotKeepTheCode) {
    BOOST_TEST(Database::Entity::EAD::Redact(R"({"userId":"jane","verificationCode":"12345678"})").find("12345678") == std::string::npos);
}

// ── Registering ─────────────────────────────────────────────────────────────

BOOST_FIXTURE_TEST_CASE(RegisteringTakesTheCodeThatWasEmailed, Server) {
    const auto code = sendCode();
    BOOST_TEST(call("send-registration-code", {{"userId", "jane"}, {"email", kEmail}}).status == 429U);
    BOOST_TEST(call("register", registration("jane", kEmail, otherThan(code))).status == 422U);
    BOOST_TEST(call("register", registration("jane", "jane@example.org", code)).status == 410U);
    BOOST_TEST(!exists("jane"));

    BOOST_TEST(call("register", registration("jane", kEmail, code)).status == 201U);
    BOOST_TEST(exists("jane"));

    // Verified already, so not asked again.
    BOOST_TEST(login().status == 200U);
}

BOOST_FIXTURE_TEST_CASE(RegisteringStillNeedsAnAddressACodeCanBeSentTo, Server) {
    BOOST_TEST(call("register", registration("jane", "no address")).status == 400U);
    BOOST_TEST(!exists("jane"));
}

BOOST_FIXTURE_TEST_CASE(OnlyAnAdministratorHasCodesSent, Server) {
    const auto code = sendCode();
    BOOST_REQUIRE_EQUAL(call("register", registration("jane", kEmail, code)).status, 201U);
    BOOST_TEST(call("send-registration-code", {{"userId", "john"}, {"email", "john@example.com"}}, "jane").status == 403U);
    BOOST_TEST(call("send-registration-code", {{"userId", "john"}, {"email", "john@example.com"}}, "").status == 401U);
}

BOOST_FIXTURE_TEST_CASE(ACodeIsNotSentForNothing, Server) {
    BOOST_TEST(call("send-registration-code", {{"userId", "admin"}, {"email", kEmail}}).status == 409U);
    BOOST_TEST(call("send-registration-code", {{"userId", "jane"}, {"email", "no address"}}).status == 400U);
    BOOST_TEST(call("send-registration-code", {{"userId", "jane"}, {"email", "jane@example.invalid"}}).status == 400U);
}

BOOST_FIXTURE_TEST_CASE(AMailServerThatIsDownIsReported, Server) {
    long unused;
    {
        const MailServer gone;
        unused = gone.port();
    }
    configure("ens.smtp.port", unused);
    BOOST_TEST(call("send-registration-code", {{"userId", "jane"}, {"email", kEmail}}).status == 502U);
}

BOOST_FIXTURE_TEST_CASE(AWorkersPrincipalAndAnInstallationWithoutVerificationNeedNoCode, Server) {
    BOOST_TEST(call("register", registration("wrk-1", "wrk-1@example.invalid")).status == 201U);
    configure("eam.email-verification.enabled", false);
    BOOST_TEST(call("register", registration("jane", kEmail)).status == 201U);
    BOOST_TEST(call("send-registration-code", {{"userId", "john"}, {"email", "john@example.com"}}).status == 400U);
}

// ── The first login ─────────────────────────────────────────────────────────

BOOST_FIXTURE_TEST_CASE(TheFirstLoginTakesTheCodeAndLaterOnesDoNot, Server) {
    const auto code = registerUnverified();
    BOOST_TEST(!stored().emailVerified);

    // Within the resend interval, so the code that was sent still stands.
    for (const auto &refused: {login(), login(otherThan(code))}) {
        BOOST_TEST((refused.status == 428U || refused.status == 422U));
        BOOST_TEST(!refused.body.contains("token"));
        BOOST_TEST(!refused.body.contains("secretAccessKey"));
    }
    BOOST_TEST(login().status == 428U);
    BOOST_TEST(login(otherThan(code)).status == 422U);
    BOOST_TEST(stored().accessKeys.empty());
    BOOST_TEST(stored().sessions.empty());
    BOOST_TEST(!stored().emailVerified);

    const auto answer = login(code);
    BOOST_TEST_REQUIRE(answer.status == 200U);
    BOOST_TEST(!answer.body.at("token").as_string().empty());
    BOOST_TEST(stored().emailVerified);
    BOOST_TEST(login().status == 200U);
}

BOOST_FIXTURE_TEST_CASE(AWrongPasswordSaysNothingAboutACode, Server) {
    const auto code = registerUnverified();
    BOOST_TEST(login({}, "wrong").status == 401U);
    BOOST_TEST(login(code, "wrong").status == 401U);
    BOOST_TEST(login(code, "a-password", "nobody").status == 401U);

    // And costs the code nothing.
    BOOST_TEST(login(code).status == 200U);
}

BOOST_FIXTURE_TEST_CASE(LoggingInWithoutACodeSendsANewOneInPlaceOfTheOld, Server) {
    configure("eam.email-verification.resend-interval", 0L);
    const auto first = registerUnverified();
    std::string second;
    {
        MailServer mail;
        configure("ens.smtp.port", mail.port());
        BOOST_TEST(login().status == 428U);
        second = codeIn(mail.body());
    }
    configure("eam.email-verification.resend-interval", 60L);
    if (first != second) BOOST_TEST(login(first).status == 422U);
    BOOST_TEST(login(second).status == 200U);
}

BOOST_FIXTURE_TEST_CASE(ACodeTriedTooOftenOnLoginIsGone, Server) {
    const auto code = registerUnverified();
    for (int i = 0; i < 4; ++i) BOOST_TEST(login(otherThan(code)).status == 422U);
    BOOST_TEST(login(otherThan(code)).status == 410U);
    BOOST_TEST(login(code).status == 410U);
    BOOST_TEST(!stored().emailVerified);
}

BOOST_FIXTURE_TEST_CASE(AMailServerThatIsDownDoesNotStopRegisteringOnlyTheLogin, Server) {
    long unused;
    {
        const MailServer gone;
        unused = gone.port();
    }
    configure("ens.smtp.port", unused);
    BOOST_TEST(call("register", registration("jane", kEmail)).status == 201U);
    BOOST_TEST(login().status == 502U);

    MailServer mail;
    configure("ens.smtp.port", mail.port());
    BOOST_TEST(login().status == 428U);
    BOOST_TEST(login(codeIn(mail.body())).status == 200U);
}

BOOST_FIXTURE_TEST_CASE(ACorrectedAddressIsTheOneTheCodeGoesTo, Server) {
    const auto old = registerUnverified();
    BOOST_REQUIRE_EQUAL(call("change-email", {{"userId", "jane"}, {"email", "jane@example.org"}}).status, 200U);
    BOOST_TEST(login(old).status == 410U);

    MailServer mail;
    configure("ens.smtp.port", mail.port());
    BOOST_TEST(login().status == 428U);
    BOOST_TEST(login(codeIn(mail.body())).status == 200U);
}

BOOST_FIXTURE_TEST_CASE(APasswordIsNoWayAroundTheCodeAnywhere, Server) {
    const auto code = registerUnverified();
    BOOST_TEST(!basicLetsIn());
    BOOST_TEST(!transferLetsIn());
    BOOST_REQUIRE_EQUAL(login(code).status, 200U);
    BOOST_TEST(basicLetsIn());
    BOOST_TEST(transferLetsIn());
}

BOOST_FIXTURE_TEST_CASE(SwitchingVerificationOffLetsEverybodyIn, Server) {
    std::ignore = registerUnverified();
    configure("eam.email-verification.enabled", false);
    BOOST_TEST(login().status == 200U);
    BOOST_TEST(basicLetsIn());
}

BOOST_AUTO_TEST_CASE(AUserStoredBeforeVerificationExistedCountsAsVerified) {
    const auto document = bsoncxx::builder::basic::make_document(bsoncxx::builder::basic::kvp("userId", "old"));
    BOOST_TEST(Database::Entity::EAM::User::fromDocument(document.view()).emailVerified);

    Database::Entity::EAM::User user;
    user.emailVerified = false;
    BOOST_TEST(!Database::Entity::EAM::User::fromDocument(user.toDocument().view()).emailVerified);
}
