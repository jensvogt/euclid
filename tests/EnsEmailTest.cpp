// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#define BOOST_TEST_MODULE EnsEmailTest
#include <boost/test/unit_test.hpp>

#include <chrono>
#include <string>
#include <vector>

#include <EnsEmail.h>

#include <euclid/database/Database.h>
#include <euclid/database/RepositoryFactory.h>

using namespace Euclid;
using Database::Entity::ENS::Email;
using Database::Entity::ENS::Subscription;

// An EMAIL subscription's delivery: a publish queues one email per such subscription, and the
// sender works through them - deleting what went out, failing what the server refused for good
// or what ran out of attempts, and putting back what may go through later, after a wait. The
// sender is a stand-in here; the SMTP conversation itself is SmtpClientTest's.

namespace {

    constexpr auto kTopic = "ern:ens:eu-central-1:000000000000:production:topic:alerts";

    std::shared_ptr<Database::IEnsRepository> freshRepository() {
        Database::Database::instance().initializeMemory();
        return Database::RepositoryFactory::instance().ensRepository();
    }

    ENS::EmailSettings settings() {
        ENS::EmailSettings settings;
        settings.enabled = true;
        settings.from = "euclid@example.com";
        settings.maxAttempts = 3;
        return settings;
    }

    Subscription subscription(const std::string &type, const std::string &target) {
        Subscription subscription;
        subscription.accountId = "000000000000";
        subscription.nameSpace = "production";
        subscription.region = "eu-central-1";
        subscription.ern = "ern:ens:eu-central-1:000000000000:subscription:" + target;
        subscription.sourceErn = kTopic;
        subscription.type = type;
        subscription.targetErn = target;
        return subscription;
    }

    std::vector<Email> emails(const Database::IEnsRepository &repo, const std::string &status = {}) {
        return repo.listEmails(kTopic, status, 0);
    }

    // Due now rather than at its backoff, so a test can send it again without waiting.
    void makeDue(Database::IEnsRepository &repo, const Email &email) {
        repo.rescheduleEmail(email.emailId, std::chrono::system_clock::now() - std::chrono::seconds(1), email.lastError);
    }

    struct Recorder {
        std::vector<Core::EmailMessage> sent;

        ENS::EmailSender sender() {
            return [this](const Core::SmtpOptions &, const Core::EmailMessage &message) { sent.push_back(message); };
        }
    };

    ENS::EmailSender failing(const bool permanent, const int code) {
        return [permanent, code](const Core::SmtpOptions &, const Core::EmailMessage &) {
            throw Core::SmtpError("refused", permanent, code);
        };
    }

}// namespace

// ── Queueing ────────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(OnlyEmailSubscriptionsGetAnEmail) {
    const auto repo = freshRepository();

    const auto queued = ENS::QueueEmails({subscription("SQS", "ern:eqs:eu-central-1:000000000000:production:queue:q"),
                                          subscription("EMAIL", "ops@example.com"),
                                          subscription("EMAIL", "dev@example.com")},
                                         kTopic, "m-1", "disk is full", {});

    BOOST_TEST(queued == 2);
    const auto pending = emails(*repo, Database::Entity::ENS::kEmailPending);
    BOOST_TEST_REQUIRE(pending.size() == 2u);
    for (const auto &email: pending) {
        BOOST_TEST(email.messageId == "m-1");
        BOOST_TEST(email.body == "disk is full");
        BOOST_TEST(email.attempts == 0);
    }
}

BOOST_AUTO_TEST_CASE(AnInactiveSubscriptionGetsNoEmail) {
    const auto repo = freshRepository();
    auto inactive = subscription("EMAIL", "ops@example.com");
    inactive.status = Database::Entity::ENS::kSubscriptionInactive;

    BOOST_TEST(ENS::QueueEmails({inactive, subscription("EMAIL", "dev@example.com")}, kTopic, "m-1", "x", {}) == 1);

    const auto pending = emails(*repo);
    BOOST_TEST_REQUIRE(pending.size() == 1u);
    BOOST_TEST(pending.front().recipient == "dev@example.com");
}

BOOST_AUTO_TEST_CASE(AFilteredSubscriptionGetsOnlyMatchingMessages) {
    const auto repo = freshRepository();
    auto filtered = subscription("EMAIL", "ops@example.com");
    filtered.filter = {{"severity", "error|fatal"}};

    BOOST_TEST(ENS::QueueEmails({filtered}, kTopic, "m-1", "x", {{"severity", {{"type", "string"}, {"value", "info"}}}}) == 0);
    BOOST_TEST(ENS::QueueEmails({filtered}, kTopic, "m-2", "x", {{"severity", {{"type", "string"}, {"value", "error"}}}}) == 1);

    const auto pending = emails(*repo);
    BOOST_TEST_REQUIRE(pending.size() == 1u);
    BOOST_TEST(pending.front().messageId == "m-2");
}

BOOST_AUTO_TEST_CASE(ATopicWithoutEmailSubscriptionsQueuesNothing) {
    const auto repo = freshRepository();

    BOOST_TEST(ENS::QueueEmails({subscription("SQS", "ern:eqs:eu-central-1:000000000000:production:queue:q")}, kTopic, "m-1", "x", {}) == 0);
    BOOST_TEST(emails(*repo).empty());
}

BOOST_AUTO_TEST_CASE(TheSubjectIsTheMessagesAttributeOrTheTopicsName) {
    const auto settings = ::settings();

    BOOST_TEST(ENS::EmailSubject(settings, kTopic, {}) == "[euclid] alerts");

    const boost::json::object attributes{{"subject", {{"type", "string"}, {"value", "Disk full on node-3"}}}};
    BOOST_TEST(ENS::EmailSubject(settings, kTopic, attributes) == "[euclid] Disk full on node-3");

    // Not a string attribute: not a subject.
    const boost::json::object number{{"subject", {{"type", "int"}, {"value", 3}}}};
    BOOST_TEST(ENS::EmailSubject(settings, kTopic, number) == "[euclid] alerts");
}

BOOST_AUTO_TEST_CASE(ALongSubjectIsCut) {
    const boost::json::object attributes{{"subject", {{"type", "string"}, {"value", std::string(5000, 'x')}}}};
    BOOST_TEST(ENS::EmailSubject(settings(), kTopic, attributes).size() < 220u);
}

// ── Who may be subscribed ───────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(NothingIsAllowedWhileEmailIsOff) {
    auto settings = ::settings();
    settings.enabled = false;
    BOOST_TEST(ENS::CheckEmailRecipient(settings, "ops@example.com").has_value());
}

BOOST_AUTO_TEST_CASE(AnAddressMustBeAPlainAddress) {
    BOOST_TEST(!ENS::CheckEmailRecipient(settings(), "ops@example.com").has_value());
    BOOST_TEST(ENS::CheckEmailRecipient(settings(), "ern:eqs:eu-central-1:000000000000:production:queue:q").has_value());
    BOOST_TEST(ENS::CheckEmailRecipient(settings(), "ops@example.com\r\nBcc: x@example.com").has_value());
}

BOOST_AUTO_TEST_CASE(AnAllowListIsHeldTo) {
    auto settings = ::settings();
    settings.allowedDomains = {"example.com"};
    BOOST_TEST(!ENS::CheckEmailRecipient(settings, "ops@EXAMPLE.com").has_value());
    BOOST_TEST(ENS::CheckEmailRecipient(settings, "ops@elsewhere.org").has_value());
    // A subdomain is another domain.
    BOOST_TEST(ENS::CheckEmailRecipient(settings, "ops@mail.example.com").has_value());
}

// ── Sending ─────────────────────────────────────────────────────────────────

BOOST_AUTO_TEST_CASE(ASentEmailIsDeleted) {
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "ops@example.com")}, kTopic, "m-1", "disk is full", {});
    Recorder recorder;

    BOOST_TEST(ENS::SendDueEmails(settings(), recorder.sender()) == 1);

    BOOST_TEST_REQUIRE(recorder.sent.size() == 1u);
    BOOST_TEST(recorder.sent[0].from == "euclid@example.com");
    BOOST_TEST(recorder.sent[0].to == std::vector<std::string>{"ops@example.com"});
    BOOST_TEST(recorder.sent[0].body == "disk is full");
    BOOST_TEST(recorder.sent[0].subject == "[euclid] alerts");
    BOOST_TEST(recorder.sent[0].messageId.ends_with("@example.com"));
    BOOST_TEST(emails(*repo).empty());

    // And is not sent again.
    BOOST_TEST(ENS::SendDueEmails(settings(), recorder.sender()) == 0);
    BOOST_TEST(recorder.sent.size() == 1u);
}

BOOST_AUTO_TEST_CASE(NothingIsSentWhileEmailIsOffAndNothingIsLost) {
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "ops@example.com")}, kTopic, "m-1", "x", {});
    auto settings = ::settings();
    settings.enabled = false;
    Recorder recorder;

    BOOST_TEST(ENS::SendDueEmails(settings, recorder.sender()) == 0);

    BOOST_TEST(recorder.sent.empty());
    BOOST_TEST(emails(*repo, Database::Entity::ENS::kEmailPending).size() == 1u);
}

BOOST_AUTO_TEST_CASE(APermanentRefusalFailsTheEmailAtOnce) {
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "nobody@example.com")}, kTopic, "m-1", "x", {});

    BOOST_TEST(ENS::SendDueEmails(settings(), failing(true, 550)) == 0);

    const auto failed = emails(*repo, Database::Entity::ENS::kEmailFailed);
    BOOST_TEST_REQUIRE(failed.size() == 1u);
    BOOST_TEST(failed[0].attempts == 1);
    BOOST_TEST(failed[0].lastError == "refused");
    BOOST_TEST(failed[0].expireAt.has_value());
}

BOOST_AUTO_TEST_CASE(ATemporaryRefusalIsTriedAgainLater) {
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "ops@example.com")}, kTopic, "m-1", "x", {});
    const auto before = std::chrono::system_clock::now();

    BOOST_TEST(ENS::SendDueEmails(settings(), failing(false, 451)) == 0);

    const auto pending = emails(*repo, Database::Entity::ENS::kEmailPending);
    BOOST_TEST_REQUIRE(pending.size() == 1u);
    BOOST_TEST(pending[0].attempts == 1);
    BOOST_TEST(pending[0].lastError == "refused");
    BOOST_TEST((pending[0].nextAttemptAt >= before + std::chrono::seconds(29)));

    // Not before its time: a second look straight away finds nothing due.
    Recorder recorder;
    BOOST_TEST(ENS::SendDueEmails(settings(), recorder.sender()) == 0);
    BOOST_TEST(recorder.sent.empty());

    // And once it is due it goes out.
    makeDue(*repo, pending[0]);
    BOOST_TEST(ENS::SendDueEmails(settings(), recorder.sender()) == 1);
    BOOST_TEST(emails(*repo).empty());
}

BOOST_AUTO_TEST_CASE(AnEmailThatKeepsFailingIsGivenUpOnAfterMaxAttempts) {
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "ops@example.com")}, kTopic, "m-1", "x", {});

    for (int attempt = 1; attempt <= 3; ++attempt) {
        ENS::SendDueEmails(settings(), failing(false, 421));
        if (const auto pending = emails(*repo, Database::Entity::ENS::kEmailPending); !pending.empty()) makeDue(*repo, pending[0]);
    }

    const auto failed = emails(*repo, Database::Entity::ENS::kEmailFailed);
    BOOST_TEST_REQUIRE(failed.size() == 1u);
    BOOST_TEST(failed[0].attempts == 3);
    BOOST_TEST(emails(*repo, Database::Entity::ENS::kEmailPending).empty());
}

BOOST_AUTO_TEST_CASE(AnUnreachableServerEndsTheBatch) {

    // Every email after the first would wait out the same timeout against the same server.
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "a@example.com"), subscription("EMAIL", "b@example.com"), subscription("EMAIL", "c@example.com")},
                     kTopic, "m-1", "x", {});
    int calls = 0;

    ENS::SendDueEmails(settings(), [&calls](const Core::SmtpOptions &, const Core::EmailMessage &) {
        ++calls;
        throw Core::SmtpError("SMTP connect failed", false, 0);
    });

    BOOST_TEST(calls == 1);
    BOOST_TEST(emails(*repo, Database::Entity::ENS::kEmailPending).size() == 3u);
}

BOOST_AUTO_TEST_CASE(AClaimedEmailIsNotClaimedTwice) {
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "ops@example.com")}, kTopic, "m-1", "x", {});

    const auto first = repo->claimNextEmail(std::chrono::seconds(300));
    BOOST_TEST_REQUIRE(first.has_value());
    BOOST_TEST(first->status == Database::Entity::ENS::kEmailSending);
    BOOST_TEST(first->attempts == 1);

    BOOST_TEST(!repo->claimNextEmail(std::chrono::seconds(300)).has_value());
}

BOOST_AUTO_TEST_CASE(AClaimThatRanOutIsClaimedAgain) {

    // The instance that claimed it died while sending.
    const auto repo = freshRepository();
    ENS::QueueEmails({subscription("EMAIL", "ops@example.com")}, kTopic, "m-1", "x", {});
    BOOST_TEST_REQUIRE(repo->claimNextEmail(std::chrono::seconds(0)).has_value());

    const auto again = repo->claimNextEmail(std::chrono::seconds(300));

    BOOST_TEST_REQUIRE(again.has_value());
    BOOST_TEST(again->attempts == 2);
}

BOOST_AUTO_TEST_CASE(TheBackoffGrowsAndStopsAtAnHour) {
    BOOST_TEST(ENS::EmailBackoff(1).count() == 30);
    BOOST_TEST(ENS::EmailBackoff(2).count() == 120);
    BOOST_TEST(ENS::EmailBackoff(3).count() == 480);
    BOOST_TEST(ENS::EmailBackoff(4).count() == 1920);
    BOOST_TEST(ENS::EmailBackoff(5).count() == 3600);
    BOOST_TEST(ENS::EmailBackoff(50).count() == 3600);
}
