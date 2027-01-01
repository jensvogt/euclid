// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <algorithm>
#include <ranges>
#include <utility>

// Euclid includes
#include <euclid/core/Permissions.h>

namespace Euclid::Core {

    namespace {

        // The module of a "<module>:<action>" permission, or the whole string when there is no
        // colon - which Matches() then fails to match, since no entry of All() is colon-less.
        std::string_view moduleOf(const std::string_view permission) {
            const auto colon = permission.find(':');
            return colon == std::string_view::npos ? permission : permission.substr(0, colon);
        }

    }// namespace

    const std::vector<std::string> &Permissions::All() {

        // Sorted as a whole, not merely within each block: the modules are listed alphabetically
        // and their actions alphabetically, and since every entry starts with its module name, that
        // makes the vector sorted - which is what Exists() binary-searches. Grouping it by module
        // as well costs nothing and is how a reader looks for what ENS offers.
        //
        // PermissionVocabularyTest re-derives this from modules/*/src/*Server.cpp and fails with
        // the exact lines to add or remove. Do not edit it to make a build pass without adding the
        // action the module actually dispatches - an entry here that no module answers grants
        // nothing, silently.
        static const std::vector<std::string> kAll = {
                // ead - 4 actions
                "ead:count-events",
                "ead:get-metrics",
                "ead:list-events",
                "ead:purge-events",

                // eag - 12 actions
                "eag:add-allowed-source",
                "eag:copy-route",
                "eag:create-route",
                "eag:delete-route",
                "eag:get-metrics",
                "eag:get-route",
                "eag:get-route-count",
                "eag:list-allowed-sources",
                "eag:list-routes",
                "eag:remove-allowed-source",
                "eag:rename-route",
                "eag:update-route",

                // eam - 47 actions
                "eam:change-email",
                "eam:change-namespace",
                "eam:change-password",
                "eam:change-userid",
                "eam:check-permission",
                "eam:copy-user",
                "eam:copy-user-group",
                "eam:create-access-key",
                "eam:create-account",
                "eam:create-namespace",
                "eam:create-role",
                "eam:create-user-group",
                "eam:delete-access-key",
                "eam:delete-account",
                "eam:delete-namespace",
                "eam:delete-role",
                "eam:delete-user",
                "eam:delete-user-group",
                "eam:get-account",
                "eam:get-metrics",
                "eam:get-namespace",
                "eam:get-role",
                "eam:get-user",
                "eam:get-user-group",
                "eam:grant-role",
                "eam:list-access-keys",
                "eam:list-accounts",
                "eam:list-grants",
                "eam:list-my-accounts",
                "eam:list-namespaces",
                "eam:list-permissions",
                "eam:list-roles",
                "eam:list-user-groups",
                "eam:list-users",
                "eam:login",
                "eam:oidc-authorize",
                "eam:oidc-callback",
                "eam:oidc-login",
                "eam:refresh-session",
                "eam:register",
                "eam:revoke-role",
                "eam:saml-acs",
                "eam:saml-authorize",
                "eam:saml-login",
                "eam:saml-metadata",
                "eam:send-registration-code",
                "eam:update-role",
                "eam:update-user-group",
                "eam:user-group-add-user",
                "eam:user-group-remove-user",

                // eap - 40 actions
                "eap:acquire-egress-permit",
                "eap:apply-infrastructure",
                "eap:apply-platform",
                "eap:assign-instance",
                "eap:clear-job-history",
                "eap:copy-application",
                "eap:create-application",
                "eap:delete-application",
                "eap:delete-egress-limit",
                "eap:delete-egress-site",
                "eap:delete-job-run",
                "eap:delete-node",
                "eap:drain-node",
                "eap:get-application",
                "eap:get-metrics",
                "eap:get-node",
                "eap:get-platform",
                "eap:issue-instance-credentials",
                "eap:list-applications",
                "eap:list-egress-sites",
                "eap:list-job-runs",
                "eap:list-nodes",
                "eap:list-platforms",
                "eap:plan-infrastructure",
                "eap:plan-platform",
                "eap:rebalance-application",
                "eap:redeploy-application",
                "eap:register-node",
                "eap:release-egress-permit",
                "eap:renew-node",
                "eap:report-egress-throttled",
                "eap:report-load",
                "eap:report-node-instance",
                "eap:restart-application",
                "eap:scale-application",
                "eap:set-application-limits",
                "eap:set-egress-limit",
                "eap:set-log-level",
                "eap:start-application",
                "eap:stop-application",
                "eap:update-application",

                // eds - 11 actions
                "eds:create-zone",
                "eds:delete-record",
                "eds:delete-zone",
                "eds:get-answer",
                "eds:get-metrics",
                "eds:get-zone",
                "eds:list-records",
                "eds:list-zones",
                "eds:put-record",
                "eds:update-record",
                "eds:update-zone",

                // ees - 6 actions
                "ees:ack-events",
                "ees:get-metrics",
                "ees:list-subscriptions",
                "ees:receive-events",
                "ees:subscribe-events",
                "ees:unsubscribe-events",

                // ekm - 15 actions
                "ekm:add-key-tag",
                "ekm:create-certificate",
                "ekm:create-key",
                "ekm:decrypt",
                "ekm:delete-certificate",
                "ekm:delete-key",
                "ekm:delete-key-tag",
                "ekm:encrypt",
                "ekm:get-certificate",
                "ekm:get-key",
                "ekm:import-certificate",
                "ekm:list-certificates",
                "ekm:list-keys",
                "ekm:revoke-key",
                "ekm:set-key-description",

                // ekv - 10 actions
                "ekv:create-table",
                "ekv:delete-item",
                "ekv:delete-table",
                "ekv:get-item",
                "ekv:get-metrics",
                "ekv:get-table",
                "ekv:list-tables",
                "ekv:put-item",
                "ekv:query",
                "ekv:scan",

                // emo - 14 actions
                "emo:average",
                "emo:create-alert-rule",
                "emo:delete-alert-rule",
                "emo:delete-dashboard",
                "emo:get-dashboard",
                "emo:list",
                "emo:list-alert-history",
                "emo:list-alert-rules",
                "emo:list-alerts",
                "emo:list-dashboards",
                "emo:list-metrics",
                "emo:push-metrics",
                "emo:save-dashboard",
                "emo:update-alert-rule",

                // ens - 30 actions
                "ens:add-topic-tag",
                "ens:create-topic",
                "ens:delete-topic",
                "ens:delete-topic-tag",
                "ens:get-message",
                "ens:get-message-attribute",
                "ens:get-message-count",
                "ens:get-topic",
                "ens:get-topic-ern",
                "ens:get-topic-metadata",
                "ens:list-emails",
                "ens:list-messages",
                "ens:list-subscriptions",
                "ens:list-topics",
                "ens:publish-message",
                "ens:purge-all-topics",
                "ens:purge-topic",
                "ens:resend-messages",
                "ens:set-message-attribute",
                "ens:set-subscription-filter",
                "ens:set-subscription-status",
                "ens:set-topic-delete-after-delivery",
                "ens:set-topic-max-message-length",
                "ens:set-topic-retention",
                "ens:set-topic-tag",
                "ens:start-topic",
                "ens:stop-topic",
                "ens:subscribe",
                "ens:unsubscribe",
                "ens:update-message-body",

                // eqs - 34 actions
                "eqs:add-metadata",
                "eqs:add-queue-tag",
                "eqs:create-queue",
                "eqs:delete-message",
                "eqs:delete-queue",
                "eqs:delete-queue-tag",
                "eqs:get-message",
                "eqs:get-message-attribute",
                "eqs:get-message-count",
                "eqs:get-message-metadata",
                "eqs:get-metadata",
                "eqs:get-metrics",
                "eqs:get-queue",
                "eqs:get-queue-ern",
                "eqs:get-queue-metadata",
                "eqs:list-messages",
                "eqs:list-queues",
                "eqs:purge-all-queues",
                "eqs:purge-queue",
                "eqs:receive-messages",
                "eqs:redrive-dlq",
                "eqs:send-message",
                "eqs:send-message-batch",
                "eqs:set-message-attribute",
                "eqs:set-message-visibility",
                "eqs:set-queue-delay",
                "eqs:set-queue-max-message-length",
                "eqs:set-queue-max-retries",
                "eqs:set-queue-tag",
                "eqs:set-queue-visibility",
                "eqs:set-visibility",
                "eqs:start-queue",
                "eqs:stop-queue",
                "eqs:update-message-body",

                // esm - 54 actions
                "esm:abort-upload",
                "esm:add-bucket-tag",
                "esm:add-object-attribute",
                "esm:archive-object",
                "esm:complete-download",
                "esm:complete-upload",
                "esm:copy-bucket",
                "esm:copy-object",
                "esm:count-objects",
                "esm:create-bucket",
                "esm:create-download",
                "esm:create-upload",
                "esm:delete-bucket",
                "esm:delete-bucket-lifecycle",
                "esm:delete-bucket-tag",
                "esm:delete-object",
                "esm:delete-object-attribute",
                "esm:delete-objects",
                "esm:disable-encryption",
                "esm:download-part",
                "esm:enable-encryption",
                "esm:get-bucket",
                "esm:get-bucket-ern",
                "esm:get-bucket-lifecycle",
                "esm:get-bucket-size",
                "esm:get-copy-job",
                "esm:get-metrics",
                "esm:get-object",
                "esm:get-object-count",
                "esm:get-object-size",
                "esm:list-buckets",
                "esm:list-object-attributes",
                "esm:list-object-versions",
                "esm:list-objects",
                "esm:list-subscriptions",
                "esm:move-object",
                "esm:purge-bucket",
                "esm:put-object",
                "esm:rename-bucket",
                "esm:rename-object",
                "esm:restore-object",
                "esm:set-bucket-internal",
                "esm:set-bucket-lifecycle",
                "esm:set-bucket-priority",
                "esm:set-bucket-tag",
                "esm:set-bucket-versioning",
                "esm:set-object-attribute",
                "esm:start-bucket",
                "esm:stop-bucket",
                "esm:subscribe",
                "esm:touch-object",
                "esm:unsubscribe",
                "esm:upload-part",
                "esm:verify-objects",

                // ess - 8 actions
                "ess:add-secret-tag",
                "ess:create-secret",
                "ess:delete-secret",
                "ess:delete-secret-tag",
                "ess:get-metrics",
                "ess:get-secret",
                "ess:list-secrets",
                "ess:update-secret",

                // ets - 8 actions, plus 7 the transfer servers themselves check
                //
                // The second group is the odd one in this file: those are not x-euclid-action
                // values on a module socket but FTP verbs and SFTP packet types, checked inside
                // euclid-ftp and euclid-sftp before the command runs. They are named ets: because
                // that is the module whose servers they belong to, and a user restricted to
                // downloads is restricted by the same grant mechanism as everything else rather
                // than by a second one. PermissionVocabularyTest derives them from the two session
                // sources exactly as it derives the rest from the dispatch tables.
                "ets:create-directory",
                "ets:create-server",
                "ets:delete-directory",
                "ets:delete-file",
                "ets:delete-server",
                "ets:get-file",
                "ets:get-metrics",
                "ets:get-server",
                "ets:list-directory",
                "ets:list-servers",
                "ets:put-file",
                "ets:rename-file",
                "ets:start-server",
                "ets:stop-server",
                "ets:update-server",
        };
        return kAll;
    }

    const std::vector<std::string> &Permissions::Modules() {

        // Consecutive de-duplication is enough because All() is sorted, so a module's entries are
        // contiguous.
        static const std::vector<std::string> kModules = [] {
            std::vector<std::string> modules;
            for (const auto &permission: All()) {
                auto module = std::string(moduleOf(permission));
                if (modules.empty() || modules.back() != module) modules.push_back(std::move(module));
            }
            return modules;
        }();
        return kModules;
    }

    const std::vector<std::string> &Permissions::UnbindableModules() {

        // emm manages every module's processes and exports every collection; emd is the document
        // store, and dispatches find/insert/replace/delete against any collection by name. Granting
        // either would hand over what every other permission exists to gate. See Permissions.h.
        static const std::vector<std::string> kUnbindable = {"emd", "emm"};
        return kUnbindable;
    }

    const std::vector<std::string> &Permissions::UngatedActions() {

        // The gate cannot ask the right question about change-namespace: the namespace being moved
        // to is in the request body, and the gate sees only the headers - so it was checking the
        // caller's grants against the namespace they are leaving. handleChangeNamespace() makes the
        // real check, against the same grants, having read the body. See Permissions.h.
        //
        // list-my-accounts is here for the other reason a gate asks the wrong question: it is about
        // the caller rather than about an account, and gating it on a grant in the account the
        // session is currently in makes it answerable only by somebody who already has what they
        // are asking about. A user with no grants anywhere - which is every user until somebody
        // gives them one - was refused the list of where they may work, which is exactly when the
        // answer matters: at sign-in, before a client knows which account to ask about. The handler
        // scopes it to the caller itself and reports nothing about anybody else.
        // list-namespaces is here for the same reason as change-namespace, one step earlier: the
        // gate matches the caller's grants against x-euclid-namespace, and at sign-in there is no
        // namespace to match - listing them is how one gets chosen. A grant narrowed to a single
        // namespace therefore failed to cover the very call that finds it, so the people most
        // likely to hold one could not open a session at all. handleListNamespaces() answers with
        // the namespaces the caller may work in, which is the check the gate was reaching for.
        static const std::vector<std::string> kUngated = {"eam:change-namespace", "eam:list-my-accounts",
                                                          "eam:list-namespaces"};
        return kUngated;
    }

    bool Permissions::IsBindable(const std::string_view module) {
        if (std::ranges::contains(UnbindableModules(), module)) return false;
        return std::ranges::contains(Modules(), module);
    }

    std::string Permissions::Of(const std::string_view target, const std::string_view action) {
        return std::string(target) + ":" + std::string(action);
    }

    bool Permissions::Exists(const std::string_view permission) {
        return std::ranges::binary_search(All(), permission);
    }

    bool Permissions::Matches(const std::string_view granted, const std::string_view required) {

        // A required permission that is not in the vocabulary is refused whatever was granted.
        // That is what keeps the unbindable modules unreachable through here, and what makes a typo
        // in a handler fail closed rather than matching a wildcard.
        if (!Exists(required)) return false;

        if (granted == Everything) return true;
        if (granted == required) return true;

        // "<module>:*", and only in that position - "*:publish-message" is not a form this accepts,
        // because "every module's publish-message" is not something anybody should be granted.
        const auto module = moduleOf(granted);
        return granted.size() == module.size() + 2 && granted.ends_with(":*") && module == moduleOf(required);
    }

    bool Permissions::IsRead(const std::string_view permission) {

        // The action half of "<module>:<action>", or the whole thing when there is no colon - so
        // this answers for a bare action as readily as for a permission.
        const auto colon = permission.find(':');
        const auto action = colon == std::string_view::npos ? permission : permission.substr(colon + 1);

        return action.starts_with("list-") || action.starts_with("get-")
               || action.starts_with("describe-") || action.starts_with("count-") || action.starts_with("verify-");
    }

    bool Permissions::IsSecondLevel(const std::string_view permission) {

        const auto colon = permission.find(':');
        const auto action = colon == std::string_view::npos ? permission : permission.substr(colon + 1);

        // What brackets a transfer is first level, though its subject is not. These are what make
        // the parts between them droppable: create-upload and complete-upload record an upload with
        // its key, its caller and its outcome, so the 1,479 parts of a 12 GB file are how the bytes
        // arrived rather than what was done. Drop the brackets too and the transfer disappears
        // entirely.
        constexpr std::array kTransferBrackets{
                std::string_view{"create-upload"}, std::string_view{"complete-upload"},
                std::string_view{"abort-upload"}, std::string_view{"create-download"},
                std::string_view{"complete-download"},
        };
        if (std::ranges::contains(kTransferBrackets, action)) return false;

        // Emptying a container is an operation on the container, whatever it was holding.
        // purge-queue, purge-bucket, purge-topic and purge-events all discard somebody else's data
        // irreversibly, which is the entry an audit is most often opened to find.
        if (action.starts_with("purge-")) return false;

        // Taking an object offline and bringing it back are an operator's decisions about what is
        // available, made by hand and rarely - the lifecycle sweep archives in bulk without a
        // request, so nothing of it reaches the trail through here. Kept, though each names one
        // object.
        constexpr std::array kLifecycleChanges{
                std::string_view{"archive-object"}, std::string_view{"restore-object"},
        };
        if (std::ranges::contains(kLifecycleChanges, action)) return false;

        // Second level though the word does not say so. Each acts on messages or items; none of
        // them names one, so the rule below cannot see it.
        //
        //   send-message-batch  - N messages in one request; reads as a batch, is a send
        //   set-visibility      - the older spelling of set-message-visibility, still dispatched
        //   query, scan         - reading a table's items, which get-/list- does not cover
        constexpr std::array kUnnamedSecondLevel{
                std::string_view{"send-message-batch"}, std::string_view{"set-visibility"},
                std::string_view{"query"}, std::string_view{"scan"},
        };
        if (std::ranges::contains(kUnnamedSecondLevel, action)) return true;

        // Matched as whole hyphen-separated words rather than as substrings, and only in the last
        // position, because the last word is the subject and anything before it is a qualifier.
        // "send-message" sends a message; "set-queue-max-message-length" sets a property of a
        // queue and merely mentions one. Both spellings, singular and plural, because euclid names
        // both ("delete-object", "delete-objects").
        constexpr std::array kSecondLevel{
                std::string_view{"message"}, std::string_view{"messages"},
                std::string_view{"object"}, std::string_view{"objects"},
                std::string_view{"item"}, std::string_view{"items"},
                std::string_view{"event"}, std::string_view{"events"},
                std::string_view{"part"}, std::string_view{"parts"},
                std::string_view{"upload"}, std::string_view{"download"},
        };

        const auto lastSeparator = action.rfind('-');
        const auto subject = lastSeparator == std::string_view::npos ? action : action.substr(lastSeparator + 1);

        if (std::ranges::contains(kSecondLevel, subject)) return true;

        // Except where the subject is a property of one, in which case the word before it says
        // whose property: set-object-attribute is an object's, set-queue-visibility is a queue's.
        if (subject == "attribute" || subject == "attributes" || subject == "visibility") {
            const auto head = action.substr(0, lastSeparator);
            const auto previous = head.rfind('-');
            const auto qualifier = previous == std::string_view::npos ? head : head.substr(previous + 1);
            return std::ranges::contains(kSecondLevel, qualifier);
        }

        return false;
    }

}// namespace Euclid::Core
