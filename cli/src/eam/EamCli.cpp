// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// C++ includes
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <memory>

#ifdef _WIN32
#include <conio.h>
// For GetConsoleMode alone - see hasTerminal(). Safe to include here despite what readPassword()
// says about this file and windows.h macros: the build defines NOMINMAX and WIN32_LEAN_AND_MEAN
// for every target (see the top-level CMakeLists.txt), so the ones worth avoiding never arrive.
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

// Boost includes
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

// Euclid includes
#include <euclid/cli/eam/EamCli.h>
#include <euclid/cli/eam/OneLogin.h>
#include <euclid/core/CryptoUtils.h>
#include <euclid/core/HttpUtils.h>
#include <euclid/core/SamlProvider.h>
#include <euclid/dto/eam/OidcAuthorizeRequest.h>
#include <euclid/dto/eam/OidcAuthorizeResponse.h>
#include <euclid/dto/eam/OidcLoginRequest.h>
#include <euclid/dto/eam/SamlAuthorizeResponse.h>

namespace Euclid::CLI {

    namespace po = boost::program_options;
    namespace net = boost::asio;
    namespace beast = boost::beast;
    namespace beast_http = boost::beast::http;
    using tcp = net::ip::tcp;

    namespace {

        // How long the browser has to come back before the login is given up on. Long enough for
        // a provider that asks for a second factor, short enough that a forgotten terminal does
        // not sit on a listening socket all day.
        constexpr auto kCallbackTimeout = std::chrono::minutes(3);

        // What the person sees in the tab the provider redirected, once the code has been caught.
        constexpr auto kCallbackPage =
                "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>euclid</title></head>"
                "<body style=\"font-family:sans-serif;padding:3rem\"><h1>Signed in</h1>"
                "<p>You can close this tab and go back to the terminal.</p></body></html>";

        // Catches the one redirect the provider sends back, on a port this process owns for the
        // length of one login.
        //
        // A loopback listener rather than a URL on the euclid gateway because the CLI is a public
        // client: it has no secret to identify itself with, so the code has to come back to the
        // machine that asked for it, and 127.0.0.1 is the one address that cannot be reached from
        // anywhere else. The port is whatever the kernel hands out - it is registered with the
        // provider as a wildcard loopback URI, which is what providers expect of a native client.
        class CallbackListener {

        public:

            CallbackListener() : _acceptor(_ioc, tcp::endpoint(net::ip::make_address("127.0.0.1"), 0)) {}

            [[nodiscard]]
            unsigned short port() const { return _acceptor.local_endpoint().port(); }

            // What the browser eventually brings back: an OIDC code, a SAML session, or the
            // provider's refusal.
            struct Callback {
                std::string code;
                std::string state;
                std::string session;
                std::string error;
            };

            // Waits for a request that carries one of those, answering anything else (a browser
            // asking for the favicon, most often) with a 404 and going back to waiting.
            //
            // @return true if a callback arrived within the timeout.
            bool wait(Callback &callback) {

                bool finished = false;

                // Re-arms itself on every request that turns out not to be the callback, so one
                // stray request does not consume the login.
                std::function<void()> accept = [&] {
                    _acceptor.async_accept([&](const beast::error_code &acceptEc, tcp::socket socket) {
                        if (acceptEc) return;

                        auto stream = std::make_shared<beast::tcp_stream>(std::move(socket));
                        auto buffer = std::make_shared<beast::flat_buffer>();
                        auto request = std::make_shared<beast_http::request<beast_http::string_body> >();

                        beast_http::async_read(*stream, *buffer, *request,
                                               [&, stream, buffer, request](const beast::error_code &readEc, std::size_t) {
                                                   if (readEc) {
                                                       accept();
                                                       return;
                                                   }

                                                   auto parameters = Core::ParseQueryParameters(request->target());

                                                   // A SAML login arrives as a form post from the
                                                   // page euclid answered the assertion with, and
                                                   // carries the whole session in its body.
                                                   if (request->method() == beast_http::verb::post) {
                                                       for (auto &[name, value]: Core::ParseQueryParameters("?" + request->body())) {
                                                           parameters[name] = value;
                                                       }
                                                   }

                                                   const auto hasCode = parameters.contains("code");
                                                   const auto hasSession = parameters.contains("session");
                                                   const auto hasError = parameters.contains("error");

                                                   if (!hasCode && !hasSession && !hasError) {
                                                       beast_http::response<beast_http::string_body> notFound{beast_http::status::not_found, request->version()};
                                                       notFound.prepare_payload();
                                                       beast::error_code ignored;
                                                       beast_http::write(*stream, notFound, ignored);
                                                       accept();
                                                       return;
                                                   }

                                                   if (hasCode) callback.code = parameters.at("code");
                                                   if (hasSession) {
                                                       try {
                                                           callback.session = Core::CryptoUtils::Base64UrlDecode(parameters.at("session"));
                                                       } catch (const std::exception &e) {
                                                           callback.error = std::string("the session euclid sent back could not be read: ") + e.what();
                                                       }
                                                   }
                                                   if (hasError) {
                                                       callback.error = parameters.at("error");
                                                       if (const auto description = parameters.find("error_description"); description != parameters.end()) {
                                                           callback.error += " (" + description->second + ")";
                                                       }
                                                   }
                                                   if (const auto it = parameters.find("state"); it != parameters.end()) callback.state = it->second;

                                                   beast_http::response<beast_http::string_body> page{beast_http::status::ok, request->version()};
                                                   page.set(beast_http::field::content_type, "text/html; charset=utf-8");
                                                   page.body() = kCallbackPage;
                                                   page.prepare_payload();
                                                   beast::error_code writeEc;
                                                   beast_http::write(*stream, page, writeEc);

                                                   finished = true;
                                               });
                    });
                };

                accept();

                const auto deadline = std::chrono::steady_clock::now() + kCallbackTimeout;
                while (!finished && std::chrono::steady_clock::now() < deadline) {
                    _ioc.restart();
                    _ioc.run_for(std::chrono::milliseconds(500));
                }
                return finished;
            }

        private:

            net::io_context _ioc;
            tcp::acceptor _acceptor;
        };

        // Best effort, and said out loud either way: the URL is always printed, so a person on a
        // machine with no browser - over ssh, in a container - can copy it somewhere that has one.
        void openBrowser(const std::string &url) {

            // Single-quoted for the shell, with any quote in the URL closed and reopened around an
            // escaped one. Nothing here comes from a stranger, but a URL is exactly the kind of
            // string that ends up somewhere it was not expected.
            std::string quoted = "'";
            for (const char c: url) {
                if (c == '\'') quoted += "'\\''";
                else quoted += c;
            }
            quoted += "'";

#ifdef _WIN32
            const std::string command = "start \"\" " + quoted;
#elif defined(__APPLE__)
            const std::string command = "open " + quoted + " >/dev/null 2>&1";
#else
            const std::string command = "xdg-open " + quoted + " >/dev/null 2>&1";
#endif
            std::ignore = std::system(command.c_str());
        }

        // Whether there is somebody to ask. Under a scheduler there is not, and a prompt nobody
        // can answer would hang the job rather than fail it - such a caller supplies what is wanted
        // through the environment instead.
        bool hasTerminal() {
#ifdef _WIN32
            // Not _isatty(): on Windows that answers "is this a character device", and NUL is one -
            // so a scheduled task, whose stdin is the null device, was told there was somebody to
            // ask and then blocked forever in _getch(), which reads the console rather than stdin.
            // A console is what is actually being asked about, and GetConsoleMode succeeds for
            // nothing else - including a stdin redirected from a file or a pipe, where there is
            // likewise nobody at a keyboard.
            DWORD consoleMode;
            return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &consoleMode) != 0;
#else
            return isatty(STDIN_FILENO) != 0;
#endif
        }

        // Reads a password from the terminal without echoing it.
        std::string readPassword(const std::string &prompt) {

            if (!hasTerminal()) return {};
            std::cerr << prompt << std::flush;

#ifdef _WIN32

            // _getch() reads the console directly and echoes nothing, so there is no console mode
            // to turn off and back on - and no need for <windows.h>, whose macros this file would
            // rather not have.
            std::string password;
            for (;;) {
                const int typed = _getch();
                if (typed == '\r' || typed == '\n' || typed == EOF) break;
                if (typed == 3) return {};// Ctrl-C
                if (typed == '\b' || typed == 127) {
                    if (!password.empty()) password.pop_back();
                    continue;
                }
                password += static_cast<char>(typed);
            }

#else

            // Echo off for the duration, and back on however this returns.
            termios original{};
            if (tcgetattr(STDIN_FILENO, &original) != 0) return {};
            termios quiet = original;
            quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);

            std::string password;
            std::getline(std::cin, password);

            tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);

#endif

            std::cerr << "\n";
            return password;
        }

        // Asks for something at the terminal, echoing it. Empty when there is no terminal, which
        // is what tells the caller that nobody could be asked.
        std::string readLine(const std::string &prompt) {

            if (!hasTerminal()) return {};

            std::cerr << prompt << std::flush;
            std::string line;
            std::getline(std::cin, line);

            // Codes get pasted with a space in the middle, and read back with a stray carriage
            // return on Windows terminals.
            std::erase_if(line, [](const unsigned char c) { return std::isspace(c) != 0; });
            return line;
        }

        // What both logins do with what came back: store the token and access key, make the
        // namespace active if one was asked for, and print the response.
        //
        // Shared because a federated login is not a different kind of session - see the eam
        // module's issueSession() - and because a difference between the two here would be a
        // difference nobody meant to introduce.
        // The account a session is to work in, from what the user typed - an account id, or an
        // account's name - checked against the accounts this user may work in. Empty when it is not
        // one of them, with the reason in `error`.
        //
        // Asked of the server with the session just issued, because only the server knows which
        // accounts a grant covers; and refused here rather than stored, because an account the user
        // may not work in is one every later command would be refused in, one at a time, for a
        // reason none of them would say.
        std::string resolveAccount(const std::string &endpoint, const std::string &caCertPath, const Credentials::Entry &entry,
                                   const std::string &wanted, std::string &error) {

            const HttpClient client(endpoint, entry, caCertPath);
            const HttpResponse response = client.Post("eam", "list-my-accounts", boost::json::object{});
            if (!response.IsSuccess()) {
                error = "could not list your accounts (HTTP " + std::to_string(response.statusCode) + "): " + boost::json::serialize(response.body);
                return {};
            }

            std::vector<std::string> known;
            std::string byName;
            for (const auto &value: response.body.at("accounts").as_array()) {
                const auto &account = value.as_object();
                const auto id = account.contains("accountId") ? std::string(account.at("accountId").as_string()) : std::string();
                const auto name = account.contains("name") ? std::string(account.at("name").as_string()) : std::string();
                // An id is exact and wins outright; a name is taken only if no id matched, since
                // nothing stops an account being named like another account's id.
                if (id == wanted) return id;
                if (!name.empty() && name == wanted && byName.empty()) byName = id;
                known.push_back(name.empty() || name == id ? id : id + " (" + name + ")");
            }
            if (!byName.empty()) return byName;

            error = "'" + wanted + "' is not an account you may work in";
            if (!known.empty()) {
                error += "; yours are: ";
                for (std::size_t i = 0; i < known.size(); ++i) error += (i ? ", " : "") + known[i];
            }
            return {};
        }

        int storeSession(const std::string &endpoint, const std::string &caCertPath, const bool pretty,
                         const boost::json::value &body, const std::string &account, const std::string &nameSpace) {

            const auto loginResponse = boost::json::value_to<Dto::EAM::LoginResponse>(body);
            if (loginResponse.token.empty()) {
                std::cerr << "error: login response did not contain a token\n";
                return 1;
            }

            Credentials::Entry entry{
                    .token = loginResponse.token,
                    .userId = loginResponse.user,
                    .accountId = loginResponse.accountId,
                    .region = loginResponse.region,
                    .accessKeyId = loginResponse.accessKeyId,
                    .secretAccessKey = loginResponse.secretAccessKey,
                    .isAdmin = loginResponse.isAdmin,
            };

            // The account before the namespace: a namespace belongs to an account, and the one
            // change-namespace checks it against is whichever the request below carries.
            if (!account.empty()) {
                std::string error;
                const auto accountId = resolveAccount(endpoint, caCertPath, entry, account, error);
                if (accountId.empty()) {
                    // Logged in all the same, in the home account: the credentials were right, and
                    // throwing the session away would make the next attempt a second password entry
                    // - or a second trip through the browser - for a typo in an account name.
                    Credentials::Save(entry);
                    std::cerr << "warning: logged in to your home account " << entry.accountId << ", but " << error << std::endl;
                    return 1;
                }
                entry.accountId = accountId;
            }

            if (!nameSpace.empty()) {
                Dto::EAM::ChangeNamespaceRequest nsRequest;
                nsRequest.ns = nameSpace;

                const HttpClient nsClient(endpoint, entry, caCertPath);
                if (const HttpResponse nsResponse = nsClient.Post("eam", "change-namespace", boost::json::value_from(nsRequest)); !nsResponse.IsSuccess()) {
                    Credentials::Save(entry);
                    std::cerr << "warning: logged in, but setting namespace failed (HTTP " << nsResponse.statusCode << "): " << boost::json::serialize(nsResponse.body) << std::endl;
                    return 1;
                }
                entry.nameSpace = nameSpace;
            }

            Credentials::Save(entry);

            // What the server answered, but naming the account the session works in now: its
            // answer says the home account, which after --account is no longer the one in use.
            auto printed = body;
            if (printed.is_object()) printed.as_object()["accountId"] = entry.accountId;
            Core::WriteJson(std::cout, printed, pretty);
            return 0;
        }

    }// namespace

    namespace {

        // Reports a failed response. A 401 means the stored bearer token was missing, invalid or
        // expired - the server doesn't say which, so the message stays generic, but the stale
        // token is cleared so the *next* command fails the same obvious way instead of silently
        // reusing a dead token.
        void reportFailure(const std::string_view action, const HttpResponse &response) {
            if (response.statusCode == 401) {
                Credentials::ClearToken();
                std::cerr << "error: " << action << " failed: not authenticated - your session is missing, invalid or expired; run 'euclid-cli eam login' again\n";
                return;
            }
            std::cerr << "error: " << action << " failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
        }

    }// namespace

    EamCli::EamCli(std::string endpoint, Credentials::Entry authentication, const bool pretty, std::string caCertPath) : _endpoint(std::move(endpoint)), _authentication(std::move(authentication)), _pretty(pretty), _caCertPath(std::move(caCertPath)) {}

    /**
     * @brief Every action this module takes, with the one-line summary each is listed by.
     *
     * @par
     * A table rather than an initialiser inside the help branch, because two things read
     * it now: "help", and tab completion. An action listed in one and not the other is an
     * action somebody cannot find.
     */
    const std::vector<std::pair<std::string, std::string> > &EamCli::Actions() {
        static const std::vector<std::pair<std::string, std::string> > kActions = {
                {"change-email", "Give a user a different email address"},
                {"change-namespace", "Switch the active namespace for this session"},
                {"change-password", "Change your own password, or reset another user's"},
                {"change-userid", "Give a user a different user ID"},
                {"copy-user", "Create a user with another user's grants and groups, under a new id and password"},
                {"copy-user-group", "Create a user group with another group's description, members and grants"},
                {"create-access-key", "Create a SigV4 access key and store it locally"},
                {"create-account", "Create a new account"},
                {"create-namespace", "Create a new namespace under an account"},
                {"check-permission", "Asks whether a user may do something, and why"},
                {"create-role", "Create a role: a named set of permissions"},
                {"create-user-group", "Create a new user group"},
                {"delete-access-key", "Delete one of your access keys"},
                {"delete-account", "Delete an existing account"},
                {"delete-namespace", "Delete an existing namespace"},
                {"delete-user", "Delete a user account"},
                {"delete-role", "Delete a role"},
                {"delete-user-group", "Delete an existing user group"},
                {"get-account", "Show one account"},
                {"get-namespace", "Show one namespace"},
                {"get-role", "Show one role and what it grants"},
                {"get-user", "Show one user"},
                {"get-user-group", "Show one user group and who is in it"},
                {"grant-role", "Give a role to a user or user group"},
                {"list-access-keys", "List your access keys"},
                {"list-accounts", "List accounts"},
                {"list-grants", "List grants: by principal, by role, or a whole account"},
                {"list-permissions", "List every permission a role can hold"},
                {"list-my-accounts", "List the accounts you may work in"},
                {"list-namespaces", "List namespaces under an account"},
                {"list-roles", "List the roles this account can bind"},
                {"list-user-groups", "List user groups"},
                {"list-users", "List user accounts"},
                {"login", "Authenticate and store a bearer token and SigV4 access key"},
                {"register", "Register a new user account"},
                {"revoke-role", "Remove one grant"},
                {"send-registration-code", "Email a verification code to a user about to be registered"},
                {"update-role", "Replace what a role grants"},
                {"update-user-group", "Change a user group's description"},
                {"user-group-add-user", "Add an user to an user group"},
                {"user-group-remove-user", "Removes an user to an user group"},
        };
        return kActions;
    }

    int EamCli::process(const std::string &action, const std::vector<std::string> &args) const {
        if (action == "help" || action == "--help" || action == "-h") {
            return PrintModuleHelp("eam", Actions());
        }
        if (action == "login") {
            return login(args);
        }
        if (action == "register") {
            return registerUser(args);
        }
        if (action == "send-registration-code") {
            return sendRegistrationCode(args);
        }
        if (action == "list-users") {
            return listUsers(args);
        }
        if (action == "delete-user") {
            return deleteUser(args);
        }
        if (action == "change-password") {
            return changePassword(args);
        }
        if (action == "change-userid") {
            return changeUserId(args);
        }
        if (action == "copy-user") {
            return copyUser(args);
        }
        if (action == "change-email") {
            return changeEmail(args);
        }
        if (action == "create-access-key") {
            return createAccessKey(args);
        }
        if (action == "list-access-keys") {
            return listAccessKeys(args);
        }
        if (action == "delete-access-key") {
            return deleteAccessKey(args);
        }
        if (action == "create-role") {
            return createRole(args);
        }
        if (action == "update-role") {
            return updateRole(args);
        }
        if (action == "get-role") {
            return getRole(args);
        }
        if (action == "get-user") {
            return getUser(args);
        }
        if (action == "get-user-group") {
            return getUserGroup(args);
        }
        if (action == "list-roles") {
            return listRoles(args);
        }
        if (action == "delete-role") {
            return deleteRole(args);
        }
        if (action == "grant-role") {
            return grantRole(args);
        }
        if (action == "revoke-role") {
            return revokeRole(args);
        }
        if (action == "list-grants") {
            return listGrants(args);
        }
        if (action == "list-permissions") {
            return listPermissions(args);
        }
        if (action == "check-permission") {
            return checkPermission(args);
        }
        if (action == "copy-user-group") {
            return copyUserGroup(args);
        }
        if (action == "update-user-group") {
            return updateUserGroup(args);
        }
        if (action == "create-user-group") {
            return createUserGroup(args);
        }
        if (action == "list-user-groups") {
            return listUserGroups(args);
        }
        if (action == "user-group-add-user") {
            return addUserToUserGroup(args);
        }
        if (action == "user-group-remove-user") {
            return removeUserFromUserGroup(args);
        }
        if (action == "delete-user-group") {
            return deleteUserGroup(args);
        }
        if (action == "create-account") {
            return createAccount(args);
        }
        if (action == "get-account") {
            return getAccount(args);
        }
        if (action == "list-accounts") {
            return listAccounts(args);
        }
        if (action == "list-my-accounts") {
            return listMyAccounts(args);
        }
        if (action == "delete-account") {
            return deleteAccount(args);
        }
        if (action == "create-namespace") {
            return createNamespace(args);
        }
        if (action == "get-namespace") {
            return getNamespace(args);
        }
        if (action == "list-namespaces") {
            return listNamespaces(args);
        }
        if (action == "delete-namespace") {
            return deleteNamespace(args);
        }
        if (action == "change-namespace") {
            return changeNamespace(args);
        }
        std::cerr << "error: unknown eam action '" << action << "'\n";
        return 1;
    }

    int EamCli::login(const std::vector<std::string> &args) const {
        po::options_description desc("eam login options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>(), "username; with --onelogin the OneLogin account to sign in as, and with --oidc/--saml not used at all (the identity provider says who you are)")
                ("password,p", po::value<std::string>(), "password; with --onelogin the OneLogin password (otherwise taken from EUCLID_ONELOGIN_PASSWORD, the configuration, or asked for), and not used at all with --oidc/--saml")
                ("oidc,o", po::bool_switch(), "authenticate through the configured OpenID Connect provider in a browser instead of with a password")
                ("saml", po::bool_switch(), "authenticate through the configured SAML identity provider in a browser instead of with a password")
                ("onelogin", po::bool_switch(), "authenticate through OneLogin's API instead of a browser: a SAML assertion is fetched with your password and one-time code (see euclid.cli.onelogin)")
                ("application", po::value<std::string>(), "with --onelogin: which configured OneLogin application to sign in to, e.g. int or prod")
                ("otp", po::value<std::string>(), "with --onelogin: the one-time code; without it the code is computed from the configured TOTP secret, or asked for")
                ("device", po::value<std::string>(), "with --onelogin: which enrolled second factor to use, by device id or type (e.g. \"Google Authenticator\"); asked for when several are enrolled")
                ("show-assertion", po::bool_switch(), "with --onelogin: print what the assertion says - the issuer, audience and recipient euclid has to be configured with - instead of logging in")
                ("account,a", po::value<std::string>(), "account to work in, by id or name; your home account if not given (see list-my-accounts)")
                ("namespace,n", po::value<std::string>(), "namespace to make active for this session, in that account")
                ("code,c", po::value<std::string>(), "with --user/--password: the verification code emailed to you, on a first login that asks for one; without it the code is asked for");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "login",
                                   "--user <username> --password <password> [--code <code>] | --oidc | --saml | --onelogin [--application <name>] [--account <id|name>] [--namespace <name>]",
                                   "Authenticates against the Euclid access module and, on success, stores the "
                                   "returned bearer token locally so it is used automatically to authenticate "
                                   "subsequent commands. Also provisions a SigV4 access key on first login (or "
                                   "reuses the existing one on later logins) and stores it alongside the token, "
                                   "so a separate 'create-access-key' call is not needed for Euclid-service commands. "
                                   "There are four ways to prove who you are, and all of them end in the same session: "
                                   "a euclid user ID and password; --oidc, which authenticates in a browser against "
                                   "the configured OpenID Connect provider; --saml, which does the same over SAML 2.0; "
                                   "and --onelogin, which fetches a SAML assertion from OneLogin's API with your "
                                   "OneLogin password and one-time code, for a login where no browser can be opened - "
                                   "that password may be given with --password, but is better taken from "
                                   "EUCLID_ONELOGIN_PASSWORD, from euclid.cli.onelogin, or from the prompt. Neither "
                                   "--oidc nor --saml asks for or sends any password at all. "
                                   "If --account is given, the session works in that account rather than your home "
                                   "one: by id or by name, and it has to be one list-my-accounts names - your home "
                                   "account, or one a role granted to you or to a group you are in covers. Every command "
                                   "afterward runs in it. "
                                   "If --namespace is given, it is validated and set as the session's active namespace "
                                   "(see euclid-cli-eam-change-namespace(1)) - in the chosen account, so the two can be "
                                   "given together - and every namespace-scoped command run afterward is automatically "
                                   "restricted to it, until changed again. "
                                   "An installation that verifies email addresses asks for the code it emailed to you on your "
                                   "first login: enter it at the terminal, or pass it with --code. Logging in without a code "
                                   "has a new one sent.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto account = vm.contains("account") ? vm["account"].as<std::string>() : std::string{};
        const auto nameSpace = vm.contains("namespace") ? vm["namespace"].as<std::string>() : std::string{};

        // Checked here rather than through po::required(), because which options are required
        // depends on the other option: --user/--password are the whole request in a password
        // login and are meaningless in a federated one.
        const bool oidc = vm["oidc"].as<bool>();
        const bool oneLogin = vm["onelogin"].as<bool>();
        const bool saml = vm["saml"].as<bool>() && !oneLogin;// --saml --onelogin means the API flow

        if (oidc && (saml || oneLogin)) {
            std::cerr << "error: --oidc and --saml are two different identity providers; pick one\n";
            return 1;
        }

        if (oneLogin) {
            // Unlike the browser flows, this one signs a person in directly, so both are meaningful
            // here - the OneLogin account and its password, not a euclid one.
            if (vm.contains("password")) {
                // Said once, not enforced: a password on a command line is visible in the shell
                // history and, while the command runs, in the process list. Whoever passes one
                // anyway has usually decided that already - in a script, or on a machine only they
                // use - and that is their call to make.
                std::cerr << "note: a password on the command line is visible in your shell history and the process list;"
                        " EUCLID_ONELOGIN_PASSWORD avoids both\n";
            }
            return loginWithOneLogin(account, nameSpace,
                                     vm.contains("application") ? vm["application"].as<std::string>() : std::string{},
                                     vm.contains("user") ? vm["user"].as<std::string>() : std::string{},
                                     vm.contains("otp") ? vm["otp"].as<std::string>() : std::string{},
                                     vm.contains("device") ? vm["device"].as<std::string>() : std::string{},
                                     vm.contains("password") ? vm["password"].as<std::string>() : std::string{},
                                     vm["show-assertion"].as<bool>());
        }

        if (oidc || saml) {
            if (vm.contains("user") || vm.contains("password")) {
                std::cerr << "error: --oidc and --saml authenticate through the identity provider; --user and --password are not used\n";
                return 1;
            }
            return oidc ? loginWithOidc(account, nameSpace) : loginWithSaml(account, nameSpace);
        }

        if (!vm.contains("user") || !vm.contains("password")) {
            std::cerr << "error: --user and --password are required, unless --oidc, --saml or --onelogin is given\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::LoginRequest request;
        request.userId = vm["user"].as<std::string>();
        request.password = vm["password"].as<std::string>();
        if (vm.contains("code")) request.verificationCode = vm["code"].as<std::string>();

        try {
            const HttpClient client(_endpoint, {}, _caCertPath);
            HttpResponse response = client.Post("eam", "login", boost::json::value_from(request));

            // 428: a first login on an installation that verifies email addresses, and no code was
            // given. One has been emailed. 422: not that code, but another try is allowed.
            while ((response.statusCode == 428 || response.statusCode == 422) && hasTerminal()) {
                std::cerr << (response.statusCode == 428 ? "Your email address has to be verified: a code was sent to it\n"
                                                         : "Wrong verification code, try again\n");
                request.verificationCode = readLine("Verification code: ");
                if (request.verificationCode.empty()) {
                    std::cerr << "error: login cancelled, no verification code entered\n";
                    return 1;
                }
                response = client.Post("eam", "login", boost::json::value_from(request));
            }

            if (!response.IsSuccess()) {
                std::cerr << "error: login failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            return storeSession(_endpoint, _caCertPath, _pretty, response.body, account, nameSpace);

        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::loginWithOidc(const std::string &account, const std::string &nameSpace) const {

        try {
            // The listener comes first: the redirect URI has to name the port it ended up on, and
            // the provider is told that URI before it ever sends anybody back to it.
            CallbackListener listener;

            Dto::EAM::OidcAuthorizeRequest authorizeRequest;
            authorizeRequest.redirectUri = "http://127.0.0.1:" + std::to_string(listener.port()) + "/callback";

            const HttpClient client(_endpoint, {}, _caCertPath);
            const HttpResponse authorizeResponse = client.Post("eam", "oidc-authorize", boost::json::value_from(authorizeRequest));
            if (!authorizeResponse.IsSuccess()) {
                std::cerr << "error: could not start the OIDC login (HTTP " << authorizeResponse.statusCode << "): "
                        << boost::json::serialize(authorizeResponse.body) << std::endl;
                return 1;
            }

            const auto authorization = boost::json::value_to<Dto::EAM::OidcAuthorizeResponse>(authorizeResponse.body);
            if (authorization.authorizationUrl.empty()) {
                std::cerr << "error: the server did not say where to authenticate\n";
                return 1;
            }

            // Printed before the browser is opened, and printed whether or not opening it works:
            // on a machine without one - over ssh, in a container - this line is the whole flow.
            std::cerr << "Opening your browser to sign in. If it does not open, go to:\n\n  "
                    << authorization.authorizationUrl << "\n\nWaiting for the callback ...\n";
            openBrowser(authorization.authorizationUrl);

            CallbackListener::Callback callback;
            if (!listener.wait(callback)) {
                std::cerr << "error: no callback from the identity provider within three minutes\n";
                return 1;
            }
            if (!callback.error.empty()) {
                std::cerr << "error: the identity provider refused the login: " << callback.error << std::endl;
                return 1;
            }

            // The state that comes back has to be the one that went out. EAM checks this too -
            // it cannot open a state it did not seal - but a mismatch caught here says plainly
            // that the callback belongs to a different login attempt.
            if (callback.state != authorization.state) {
                std::cerr << "error: the callback does not belong to this login attempt\n";
                return 1;
            }

            Dto::EAM::OidcLoginRequest loginRequest;
            loginRequest.code = callback.code;
            loginRequest.state = callback.state;

            const HttpResponse response = client.Post("eam", "oidc-login", boost::json::value_from(loginRequest));
            if (!response.IsSuccess()) {
                std::cerr << "error: login failed (HTTP " << response.statusCode << "): " << boost::json::serialize(response.body) << std::endl;
                return 1;
            }

            return storeSession(_endpoint, _caCertPath, _pretty, response.body, account, nameSpace);

        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::loginWithSaml(const std::string &account, const std::string &nameSpace) const {

        try {
            CallbackListener listener;

            // Where euclid should send the browser once the assertion has been accepted. Unlike
            // the OIDC flow, this is not a redirect URI the identity provider ever sees: the
            // provider posts its assertion to the gateway, and only afterwards does euclid hand
            // the finished session to this listener. Nothing about the CLI has to be registered
            // with the provider.
            boost::json::object request{{"returnTo", "http://127.0.0.1:" + std::to_string(listener.port()) + "/callback"}};

            const HttpClient client(_endpoint, {}, _caCertPath);
            const HttpResponse authorizeResponse = client.Post("eam", "saml-authorize", request);
            if (!authorizeResponse.IsSuccess()) {
                std::cerr << "error: could not start the SAML login (HTTP " << authorizeResponse.statusCode << "): "
                        << boost::json::serialize(authorizeResponse.body) << std::endl;
                return 1;
            }

            const auto authentication = boost::json::value_to<Dto::EAM::SamlAuthorizeResponse>(authorizeResponse.body);
            if (authentication.authenticationUrl.empty()) {
                std::cerr << "error: the server did not say where to authenticate\n";
                return 1;
            }

            std::cerr << "Opening your browser to sign in. If it does not open, go to:\n\n  "
                    << authentication.authenticationUrl << "\n\nWaiting for the callback ...\n";
            openBrowser(authentication.authenticationUrl);

            CallbackListener::Callback callback;
            if (!listener.wait(callback)) {
                std::cerr << "error: no callback from the identity provider within three minutes\n";
                return 1;
            }
            if (!callback.error.empty()) {
                std::cerr << "error: the identity provider refused the login: " << callback.error << std::endl;
                return 1;
            }
            if (callback.session.empty()) {
                std::cerr << "error: the callback carried no session\n";
                return 1;
            }

            boost::system::error_code ec;
            const auto session = boost::json::parse(callback.session, ec);
            if (ec) {
                std::cerr << "error: the session euclid sent back is not valid JSON\n";
                return 1;
            }

            return storeSession(_endpoint, _caCertPath, _pretty, session, account, nameSpace);

        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::loginWithOneLogin(const std::string &account, const std::string &nameSpace, const std::string &application,
                                  const std::string &user, const std::string &oneTimeCode,
                                  const std::string &device, const std::string &givenPassword,
                                  const bool showAssertion) const {

        try {
            auto config = OneLoginConfiguration::Read();
            if (!application.empty()) config.application = application;
            if (!user.empty()) config.user = user;
            if (!device.empty()) config.device = device;

            // What was typed on the command line beats what the environment and the file say: it
            // is the most explicit thing the person did.
            if (!givenPassword.empty()) config.password = givenPassword;

            if (const auto problems = config.Validate(); !problems.empty()) {
                std::cerr << "error: OneLogin is not configured for this:\n";
                for (const auto &problem: problems) std::cerr << "  - " << problem << "\n";
                std::cerr << "\nSet euclid.cli.onelogin in the configuration file, or the matching EUCLID_ONELOGIN_* variables.\n";
                return 1;
            }

            auto password = config.password;
            if (password.empty()) password = readPassword("OneLogin password for " + config.user + ": ");
            if (password.empty()) {
                std::cerr << "error: no password: set EUCLID_ONELOGIN_PASSWORD, put it in euclid.cli.onelogin.password, or run this where a terminal can ask for it\n";
                return 1;
            }

            std::cerr << "Asking OneLogin for a SAML assertion ...\n";
            const OneLoginClient client(config, _caCertPath);

            // Asked for only if OneLogin actually wants one, and only if it could not be computed:
            // see OneLoginClient::OneTimeCodeProvider.
            const auto assertion = client.SamlAssertion(
                    password, oneTimeCode,
                    [](const std::string &deviceType) {
                        return readLine(deviceType.empty()
                                            ? "OneLogin one-time code: "
                                            : "OneLogin one-time code (" + deviceType + "): ");
                    },
                    [](const std::vector<OneLoginClient::Device> &devices) -> std::size_t {
                        // Listed rather than guessed at. Which of somebody's authenticators comes
                        // back first is OneLogin's business, not theirs, and a code from the wrong
                        // one is refused in a way that never says so.
                        std::cerr << "OneLogin has more than one second factor enrolled:\n";
                        for (std::size_t i = 0; i < devices.size(); ++i) {
                            std::cerr << "  " << i + 1 << ") " << devices[i].type << " (" << devices[i].id << ")\n";
                        }

                        const auto answer = readLine("Which one? [1] ");
                        if (answer.empty()) return 0;

                        try {
                            const auto picked = std::stoul(answer);
                            if (picked >= 1 && picked <= devices.size()) return picked - 1;
                        } catch (const std::exception &) {
                            // Not a number: fall through to the first, which is what the prompt
                            // offered as the default anyway.
                        }
                        return 0;
                    });

            // Setting an installation up is a chicken and egg problem otherwise: euclid refuses an
            // assertion until it is configured for this provider, and what to configure is written
            // in the assertion. So it can be read out instead of posted.
            if (showAssertion) {
                const auto description = Core::SamlResponseVerifier::Describe(Core::CryptoUtils::Base64Decode(assertion));
                if (!description.has_value()) {
                    std::cerr << "error: OneLogin returned something that is not a SAML response\n";
                    return 1;
                }

                std::cout << "What the assertion says (unverified - this is what the document claims):\n\n"
                        << "  euclid.modules.eam.saml.idp-entity-id : " << description->issuer << "\n"
                        << "  euclid.modules.eam.saml.entity-id     : " << description->audience << "\n"
                        << "  euclid.modules.eam.saml.acs-url       : " << description->recipient << "\n\n"
                        << "  subject                               : " << description->nameId << "\n"
                        << "  valid until                           : " << description->notOnOrAfter << "\n"
                        << "  signed                                : " << (description->hasSignature ? "yes" : "no") << "\n";

                if (!description->attributes.empty()) {
                    std::cout << "\n  attributes (for saml.username-attribute / saml.email-attribute):\n";
                    for (const auto &attribute: description->attributes) std::cout << "    " << attribute << "\n";
                }

                std::cout << "\nThe signing certificate is not in the assertion; take it from the application's SSO tab\n"
                        "in OneLogin and point saml.idp-certificate-file at it.\n";
                return 0;
            }

            // Handed to euclid the same way a browser's form post would deliver it, and verified
            // the same way - the signature is what is trusted, not how it arrived.
            const boost::json::object request{{"samlResponse", assertion}, {"relayState", ""}};

            const HttpClient euclid(_endpoint, {}, _caCertPath);
            const HttpResponse response = euclid.Post("eam", "saml-acs", request);
            if (!response.IsSuccess()) {
                std::cerr << "error: euclid refused the assertion (HTTP " << response.statusCode << "): "
                        << boost::json::serialize(response.body) << std::endl;

                // The one refusal worth explaining, because it is a setting rather than a mistake:
                // an assertion fetched this way answers no request euclid made.
                if (boost::json::serialize(response.body).find("Unsolicited logins are not enabled") != std::string::npos) {
                    std::cerr << "\nAn assertion fetched through OneLogin's API is unsolicited by definition - there is no\n"
                            "login request from euclid for it to answer. Set euclid.modules.eam.saml.allow-idp-initiated\n"
                            "to true on the server to accept these.\n";
                }
                return 1;
            }

            return storeSession(_endpoint, _caCertPath, _pretty, response.body, account, nameSpace);

        } catch (const OneLoginError &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::registerUser(const std::vector<std::string> &args) const {
        po::options_description desc("eam register options", kHelpLineLength);
        desc.add_options()
                ("region,r", po::value<std::string>()->required(), "region name")
                ("account-id,a", po::value<std::string>()->required(), "account ID")
                ("user,u", po::value<std::string>()->required(), "username")
                ("email,e", po::value<std::string>()->required(), "email")
                ("password,p", po::value<std::string>()->required(), "password")
                ("code,c", po::value<std::string>(), "verification code sent with send-registration-code; without it the user is asked for one on their first login, where the installation verifies email addresses");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "register", "--user <username> --email <email> --password <password> --region <region> --account-id <account-id> [--code <code>]",
                                   "Registers a new user account with the Euclid access module. An installation that verifies email addresses emails the "
                                   "user an 8-digit code, which they are asked for on their first login. To verify the address beforehand instead, "
                                   "send the code with send-registration-code and pass it with --code.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::RegisterRequest request;
        request.region = vm["region"].as<std::string>();
        request.accountId = vm["account-id"].as<std::string>();
        request.userId = vm["user"].as<std::string>();
        request.password = vm["password"].as<std::string>();
        request.email = vm["email"].as<std::string>();
        if (vm.contains("code")) request.verificationCode = vm["code"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "register", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("register", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::sendRegistrationCode(const std::vector<std::string> &args) const {
        po::options_description desc("eam send-registration-code options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>()->required(), "username that will be registered")
                ("email,e", po::value<std::string>()->required(), "email address to verify, as register will be given it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "send-registration-code", "--user <username> --email <email>",
                                   "Emails an 8-digit verification code to a user about to be registered, to be passed to register with --code. Only needed "
                                   "to verify the address before the user exists: registered without a code, they are asked for one on their first "
                                   "login. Requires an installation that verifies email addresses.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::SendRegistrationCodeRequest request;
        request.userId = vm["user"].as<std::string>();
        request.email = vm["email"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "send-registration-code", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                reportFailure("send-registration-code", response);
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listUsers(const std::vector<std::string> &args) const {
        po::options_description desc("eam list users", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "user name prefix")
                ("regex,r", po::value<std::string>(), "only those whose name matches this regular expression (PCRE syntax), anywhere in the name unless "
                                                      "anchored with ^ or $; not together with --prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("userId"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-users", "[--prefix <prefix> | --regex <pattern>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists user accounts, optionally filtered by name prefix or by a regular expression over the user id, and paginated. Sort-column can be 'name', 'userId', 'email'. Sort-direction"
                                   "can be one of 'asc', 'desc'",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (vm.contains("regex") && vm.contains("prefix")) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }

        Dto::EAM::ListUserRequest request;
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-users", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("list-users", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::deleteUser(const std::vector<std::string> &args) const {
        po::options_description desc("eam delete user", kHelpLineLength);
        desc.add_options()
                ("userId,u", po::value<std::string>()->required(), "user ID");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "delete-user", "--userId <userId>",
                                   "Deletes an existing user account.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::DeleteUserRequest request;
        request.userId = vm["userId"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "delete-user", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("delete-user", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::changePassword(const std::vector<std::string> &args) const {
        po::options_description desc("eam change-password options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>(), "user whose password to reset; omit for your own, which is the only one you can change without being an administrator")
                ("old-password,o", po::value<std::string>(), "your current password; asked for at the terminal if omitted, and not used when resetting somebody else's")
                ("new-password,n", po::value<std::string>(), "the new password; asked for twice at the terminal if omitted");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "change-password", "[--user <userId>] [--old-password <password>] [--new-password <password>]",
                                   "Replaces a password.\n\n"
                                   "Without --user this changes your own, and the current password has to be given as well - "
                                   "so a session somebody walked away from cannot be turned into the account itself. With "
                                   "--user naming somebody else it is an administrator's reset, which takes no old password "
                                   "because an administrator is not supposed to know one.\n\n"
                                   "A password left off the command line is asked for at the terminal without being echoed, "
                                   "and a new one asked for that way is asked for twice - a command line is visible in the "
                                   "shell history and, while the command runs, in the process list. Where there is no "
                                   "terminal to ask at, as under a scheduler, the options are the only way.\n\n"
                                   "Your session is not ended by this: the bearer token it holds stays valid until it "
                                   "expires, and the new password is what the next login wants.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto userId = vm.contains("user") ? vm["user"].as<std::string>() : std::string{};

        // Naming yourself is a change rather than a reset, which is also how the server reads it -
        // so the old password is asked for here rather than sent empty and refused there.
        const bool ownPassword = userId.empty() || userId == _authentication.userId;

        if (!ownPassword && vm.contains("old-password")) {
            std::cerr << "error: --old-password is for changing your own; resetting " << userId << "'s takes administrator privileges instead\n";
            return 1;
        }

        // Said once, not enforced - the same note "login" gives, and for the same reason: whoever
        // passes one anyway is usually in a script and has already decided.
        if (vm.contains("old-password") || vm.contains("new-password")) {
            std::cerr << "note: a password on the command line is visible in your shell history and the process list;"
                    " leaving it out asks for it at the terminal instead\n";
        }

        std::string oldPassword = vm.contains("old-password") ? vm["old-password"].as<std::string>() : std::string{};
        if (ownPassword && oldPassword.empty()) {
            oldPassword = readPassword("Current password: ");
            if (oldPassword.empty()) {
                std::cerr << "error: changing your own password needs the current one; pass --old-password where there is no terminal to ask at\n";
                return 1;
            }
        }

        std::string newPassword = vm.contains("new-password") ? vm["new-password"].as<std::string>() : std::string{};
        if (newPassword.empty()) {
            newPassword = readPassword("New password: ");
            if (newPassword.empty()) {
                std::cerr << "error: no new password given; pass --new-password where there is no terminal to ask at\n";
                return 1;
            }

            // Asked for twice because it is not echoed: a typo in a password nobody can see is
            // otherwise found at the next login, when nothing remembers what was typed.
            if (readPassword("New password again: ") != newPassword) {
                std::cerr << "error: the two new passwords do not match\n";
                return 1;
            }
        }

        Dto::EAM::ChangePasswordRequest request;
        request.userId = userId;
        request.oldPassword = oldPassword;
        request.newPassword = newPassword;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "change-password", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("change-password", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::changeUserId(const std::vector<std::string> &args) const {
        po::options_description desc("eam change-userid options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>()->required(), "user to rename")
                ("new-user,n", po::value<std::string>()->required(), "the id they should have from now on");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "change-userid", "--user <userId> --new-user <userId>",
                                   "Gives a user a different user ID. Requires administrator privileges.\n\n"
                                   "What moves with the name: the user's ERN, every grant written to it, and their "
                                   "membership of any user group - a group's membership is a list of user ids. Without "
                                   "that the user would authenticate perfectly and hold nothing, which is a failure that "
                                   "looks like a permissions bug for as long as it takes to find.\n\n"
                                   "What does not move: the history. An audit record says who did something under the "
                                   "name they did it under, and the owner recorded on a bucket, a queue or an object "
                                   "names who made it. Access keys travel with the user and keep their ids, so anything "
                                   "signing with one goes on working.\n\n"
                                   "Refused when another user holds the new id, and when an application runs as this "
                                   "one - an application records its identity by id, so renaming it out from under the "
                                   "application would leave it running and refused everything it calls. Point the "
                                   "application elsewhere with 'eap update-application --user' first.\n\n"
                                   "A session already open is not ended: its bearer token names the old id and stays "
                                   "valid until it expires, and cannot be refreshed after that.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::ChangeUserIdRequest request;
        request.userId = vm["user"].as<std::string>();
        request.newUserId = vm["new-user"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            const HttpResponse response = client.Post("eam", "change-userid", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                reportFailure("change-userid", response);
                return 1;
            }

            // The renamed user, as get-user would report them - so a script can read the new ERN
            // out of the answer rather than building it.
            Core::WriteJson(std::cout, response.body, _pretty);

            // Said rather than left to be discovered: the caller who renames themselves keeps a
            // session naming an id that no longer exists, and every call after this one is a 401
            // that reads as the server having gone wrong.
            if (request.userId == _authentication.userId) {
                std::cerr << "note: you renamed yourself; log in again as '" << request.newUserId
                        << "' - the session this used names the old id\n";
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::copyUser(const std::vector<std::string> &args) const {
        po::options_description desc("eam copy-user options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>()->required(), "user to copy")
                ("new-user,n", po::value<std::string>()->required(), "the new user's id")
                ("email,e", po::value<std::string>()->required(), "the new user's email; must not be used by anybody else")
                ("password,p", po::value<std::string>(), "the new user's password; asked for twice at the terminal if omitted");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "copy-user", "--user <userId> --new-user <userId> --email <email> [--password <password>]",
                                   "Creates a new user who stands where an existing one stands. Requires administrator "
                                   "privileges.\n\n"
                                   "Copied: the account and region, whether login is enabled, every role grant the user "
                                   "holds - same role, namespaces and resources, recorded as granted by you - and membership "
                                   "of every user group they are in, the administrators group included, so a copy of an "
                                   "administrator is one.\n\n"
                                   "Not copied: the user id and password, which are the new user's own; the email, which is "
                                   "unique across users, so --email is required; the access keys, the federated identity and "
                                   "the sessions, each of which is a way of being the original rather than standing where "
                                   "they stand. Nothing that names the original in the history - audit records, owners - "
                                   "changes.\n\n"
                                   "A password left off the command line is asked for twice at the terminal without being "
                                   "echoed. A user whose login is disabled, such as an application's identity, is copied "
                                   "with login disabled: the password is stored but not usable until login is enabled.\n\n"
                                   "Refused when the new id or the email is taken. If copying the grants or groups fails "
                                   "partway, the new user is removed again rather than left holding half the rights.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        std::string password;
        if (vm.contains("password")) {
            password = vm["password"].as<std::string>();
            std::cerr << "note: a password on the command line is visible in your shell history and the process list;"
                    " leaving it out asks for it at the terminal instead\n";
        } else {
            password = readPassword("Password for the new user: ");
            if (password.empty()) {
                std::cerr << "error: no password given; pass --password where there is no terminal to ask at\n";
                return 1;
            }
            if (readPassword("Password again: ") != password) {
                std::cerr << "error: the two passwords do not match\n";
                return 1;
            }
        }

        Dto::EAM::CopyUserRequest request;
        request.userId = vm["user"].as<std::string>();
        request.newUserId = vm["new-user"].as<std::string>();
        request.email = vm["email"].as<std::string>();
        request.password = password;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            const HttpResponse response = client.Post("eam", "copy-user", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                reportFailure("copy-user", response);
                return 1;
            }

            // The new user as get-user would report them, with how many grants and groups came along.
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::changeEmail(const std::vector<std::string> &args) const {
        po::options_description desc("eam change-email options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>()->required(), "user whose address is changing")
                ("email,e", po::value<std::string>()->required(), "the address they should have from now on");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "change-email", "--user <userId> --email <address>",
                                   "Gives a user a different email address. Requires administrator privileges.\n\n"
                                   "An address is a way in and not merely a detail recorded about a user: login "
                                   "accepts one in place of a user id. Which is why this is an action on somebody, "
                                   "named outright, rather than one that means 'me' when it names nobody.\n\n"
                                   "Refused when another user already holds the address - addresses are unique "
                                   "across the installation, and two users sharing one would make login ambiguous.\n\n"
                                   "Nothing else about the user changes: the user id, the ERN built from it, their "
                                   "grants, their group memberships and their access keys all stay as they were. A "
                                   "session already open keeps working, and the next login has to use the new "
                                   "address - or the user id, which never stopped working.\n\n"
                                   "There is no way to clear an address here. An empty one is refused rather than "
                                   "stored, because an account with no address and an account stored with an empty "
                                   "one are not the same thing to the index that keeps addresses unique.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::ChangeEmailRequest request;
        request.userId = vm["user"].as<std::string>();
        request.email = vm["email"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            const HttpResponse response = client.Post("eam", "change-email", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                reportFailure("change-email", response);
                return 1;
            }

            // The user as get-user would report them, so a script can read back what was stored
            // rather than assume it.
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;

        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::createAccessKey(const std::vector<std::string> &args) const {
        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "create-access-key", "",
                                   "Creates a new SigV4 access key for the logged-in user and stores it locally "
                                   "so subsequent Euclid-service commands sign requests with it instead of the "
                                   "bearer token. The secret is only ever shown once, right here.",
                                   {});
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "create-access-key", boost::json::value());

            if (!response.IsSuccess()) {
                reportFailure("create-access-key", response);
                return 1;
            }

            const auto created = boost::json::value_to<Dto::EAM::CreateAccessKeyResponse>(response.body);

            auto entry = _authentication;
            entry.accessKeyId = created.accessKeyId;
            entry.secretAccessKey = created.secretAccessKey;
            Credentials::Save(entry);

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listAccessKeys(const std::vector<std::string> &args) const {
        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-access-keys", "",
                                   "Lists the logged-in user's own access keys. Secrets are never returned "
                                   "after creation.",
                                   {});
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-access-keys", boost::json::value());

            if (!response.IsSuccess()) {
                reportFailure("list-access-keys", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::deleteAccessKey(const std::vector<std::string> &args) const {
        po::options_description desc("eam delete access key", kHelpLineLength);
        desc.add_options()
                ("accessKeyId,k", po::value<std::string>()->required(), "access key ID");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "delete-access-key", "--accessKeyId <accessKeyId>",
                                   "Deletes one of the logged-in user's own access keys.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::DeleteAccessKeyRequest request;
        request.accessKeyId = vm["accessKeyId"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "delete-access-key", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("delete-access-key", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::copyUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam copy-user-group options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "group to copy, by name or ERN")
                ("new-name,N", po::value<std::string>()->required(), "the new group's name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "copy-user-group", "--name <name|ern> --new-name <name>",
                                   "Creates a new user group that is everything an existing one is, under another name. "
                                   "Requires administrator privileges.\n\n"
                                   "Copied: the account, region and description; every member; and every role grant the "
                                   "group holds - same role, namespaces and resources, recorded as granted by you. A group's "
                                   "rights are its grants, which its members hold through it, so a copy without them would "
                                   "give its members nothing.\n\n"
                                   "Not copied: the name and the ERN built from it - and what a name means rather than holds. "
                                   "Administrator status is membership of the group called \"administrator\", so a copy of "
                                   "it has the same members and grants and makes nobody an administrator.\n\n"
                                   "The original is not changed. Refused when the new name is taken. If copying the grants "
                                   "fails partway, the new group is removed again.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::CopyUserGroupRequest request;
        request.name = vm["name"].as<std::string>();
        request.newName = vm["new-name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "copy-user-group", boost::json::value_from(request));
            if (!response.IsSuccess()) {
                reportFailure("copy-user-group", response);
                return 1;
            }

            // The new group as get-user-group would report it, with how many members and grants came along.
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::createUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam create user group options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "group name")
                ("description,d", po::value<std::string>()->default_value(""), "group description");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "create-user-group", "--name <name> [--description <description>]",
                                   "Creates a new, empty user group. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::CreateUserGroupRequest request;
        request.name = vm["name"].as<std::string>();
        request.description = vm["description"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "create-user-group", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("create-user-group", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::updateUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam update-user-group options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "user group, by name or ERN")
                ("description,d", po::value<std::string>()->required(), "new description; an empty one (--description=) clears it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "update-user-group", "--name <name|ern> --description <description>",
                                   "Changes a user group's description. A group's name cannot be changed: every grant to the group refers to it. Its members "
                                   "are changed with user-group-add-user and user-group-remove-user. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::UpdateUserGroupRequest request;
        request.name = vm["name"].as<std::string>();
        request.description = vm["description"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "update-user-group", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("update-user-group", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listUserGroups(const std::vector<std::string> &args) const {
        po::options_description desc("eam list user groups", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "user group name prefix")
                ("regex,r", po::value<std::string>(), "only those whose name matches this regular expression (PCRE syntax), anywhere in the name unless "
                                                      "anchored with ^ or $; not together with --prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-user-groups", "[--prefix <prefix> | --regex <pattern>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists user groups, optionally filtered by name prefix or by a regular expression over the name, and paginated. Paginated: page-size defaults to 10, page-index to 0, sort-column to \"created\""
                                   "and sort-direction to \"asc\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (vm.contains("regex") && vm.contains("prefix")) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }

        Dto::EAM::ListUserGroupsRequest request;
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-user-groups", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("list-user-groups", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::addUserToUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam add user to user group options", kHelpLineLength);
        desc.add_options()
                ("user-group,g", po::value<std::string>()->required(), "user group, by name or ERN")
                ("user,u", po::value<std::string>()->required(), "user, by id or ERN");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "user-group-add-user", "--user-group <name|ERN> --user <id|ERN>",
                                   "Adds a user to a user group. Both take either spelling: the name and user id that "
                                   "\"eam list-user-groups\" and \"eam list-users\" show, or the full ERN of each. A "
                                   "value beginning \"ern:\" is read as an ERN and anything else as a name.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::UserGroupAddUserRequest request;
        request.user = vm["user"].as<std::string>();
        request.userGroup = vm["user-group"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "user-group-add-user", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("user-group-add-user", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::removeUserFromUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam remove user from a user group options", kHelpLineLength);
        desc.add_options()
                ("user-group,g", po::value<std::string>()->required(), "user group, by name or ERN")
                ("user,u", po::value<std::string>()->required(), "user, by id or ERN");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "user-group-remove-user", "--user-group <name|ERN> --user <id|ERN>",
                                   "Removes a user from a user group. Both take either spelling: the name and user id "
                                   "that \"eam list-user-groups\" and \"eam list-users\" show, or the full ERN of each.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::UserGroupRemoveUserRequest request;
        request.user = vm["user"].as<std::string>();
        request.userGroup = vm["user-group"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "user-group-remove-user", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("user-group-remove-user", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::deleteUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam delete user group options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "group name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "delete-user-group", "--name <name>",
                                   "Deletes an existing user group. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::DeleteUserGroupRequest request;
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "delete-user-group", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("delete-user-group", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::createAccount(const std::vector<std::string> &args) const {
        po::options_description desc("eam create account options", kHelpLineLength);
        desc.add_options()
                ("account-id,a", po::value<std::string>()->required(), "account ID")
                ("name,n", po::value<std::string>()->required(), "account name")
                ("description,d", po::value<std::string>()->default_value(""), "account description");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "create-account", "--account-id <accountId> --name <name> [--description <description>]",
                                   "Creates a new account. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::CreateAccountRequest request;
        request.accountId = vm["account-id"].as<std::string>();
        request.name = vm["name"].as<std::string>();
        request.description = vm["description"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "create-account", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("create-account", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::getAccount(const std::vector<std::string> &args) const {
        po::options_description desc("eam get-account options", kHelpLineLength);
        desc.add_options()
                ("account,a", po::value<std::string>()->required(), "account ID; a full ERN also works");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "get-account", "--account <accountId|ern>",
                                   "Shows one account as JSON: its ID, name, ERN, description and when it was created "
                                   "and last changed.\n\n"
                                   "The same description \"list-accounts\" gives of each of its own, for one account.\n\n"
                                   "An account is named by its ID rather than by its name - the ID is what an ERN's "
                                   "fourth field carries and what every resource is scoped by, while the name is "
                                   "descriptive and addresses nothing. An ERN is accepted too. Requires administrator "
                                   "privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto account = vm["account"].as<std::string>();
        Dto::EAM::GetAccountRequest request;
        if (account.starts_with("ern:")) {
            request.ern = account;
        } else {
            request.accountId = account;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "get-account", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("get-account", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listMyAccounts(const std::vector<std::string> &args) const {
        po::options_description desc("eam list-my-accounts options", kHelpLineLength);

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-my-accounts", "",
                                   "Lists the accounts you may work in, as the signed-in user: your home account - the "
                                   "one you were registered in - and every account a role granted to you, or to a group "
                                   "you are in, names.\n\n"
                                   "Unlike list-accounts, which is an administrator's view of every account there is, "
                                   "this one is about the caller and needs no privileges. An administrator asking gets "
                                   "all of them, since being an administrator is permission everywhere rather than a "
                                   "grant anywhere.\n\n"
                                   "The answer also carries homeAccountId, which is the account to work in when nothing "
                                   "else has been chosen.",
                                   desc);
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-my-accounts", boost::json::object{});
            if (!response.IsSuccess()) {
                reportFailure("list-my-accounts", response);
                return 1;
            }
            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listAccounts(const std::vector<std::string> &args) const {
        po::options_description desc("eam list accounts", kHelpLineLength);
        desc.add_options()
                ("prefix,p", po::value<std::string>(), "account ID prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("accountId"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-accounts", "[--prefix <prefix>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists accounts, optionally filtered by accountId prefix and paginated. Paginated: page-size defaults to 10, page-index to 0, sort-column to \"accountId\""
                                   "and sort-direction to \"asc\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::ListAccountsRequest request;
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-accounts", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("list-accounts", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::deleteAccount(const std::vector<std::string> &args) const {
        po::options_description desc("eam delete account options", kHelpLineLength);
        desc.add_options()
                ("account-id,a", po::value<std::string>()->required(), "account ID");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "delete-account", "--account-id <accountId>",
                                   "Deletes an existing account. Requires administrator privileges, and the "
                                   "account must have no remaining namespaces or user grants.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::DeleteAccountRequest request;
        request.accountId = vm["account-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "delete-account", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("delete-account", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::createNamespace(const std::vector<std::string> &args) const {
        po::options_description desc("eam create namespace options", kHelpLineLength);
        desc.add_options()
                ("account-id,a", po::value<std::string>()->required(), "account ID")
                ("name,n", po::value<std::string>()->required(), "namespace name")
                ("description,d", po::value<std::string>()->default_value(""), "namespace description");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "create-namespace", "--account-id <accountId> --name <name> [--description <description>]",
                                   "Creates a new namespace under an account. Requires administrator privileges "
                                   "on that account.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::CreateNamespaceRequest request;
        request.accountId = vm["account-id"].as<std::string>();
        request.name = vm["name"].as<std::string>();
        request.description = vm["description"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "create-namespace", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("create-namespace", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::getNamespace(const std::vector<std::string> &args) const {
        po::options_description desc("eam get-namespace options", kHelpLineLength);
        desc.add_options()
                ("account,a", po::value<std::string>(), "account ID; not needed when --name is a full ERN")
                ("name,n", po::value<std::string>()->required(), "namespace name; a full ERN also works");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "get-namespace", "--account <accountId> --name <name> | --name <ern>",
                                   "Shows one namespace as JSON: its account, name, ERN, description and when it was "
                                   "created and last changed.\n\n"
                                   "The same description \"list-namespaces\" gives of each of its own, for one namespace. "
                                   "A namespace's name is unique only within its account, so it is named by account ID "
                                   "and name together, or by its ERN alone.\n\n"
                                   "Answers for the namespaces you may work in: an account administrator sees every one, "
                                   "anybody else those a grant in the account names. Any other namespace is reported as "
                                   "not found.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto name = vm["name"].as<std::string>();
        Dto::EAM::GetNamespaceRequest request;
        if (name.starts_with("ern:")) {
            request.ern = name;
        } else {
            if (!vm.contains("account")) {
                std::cerr << "error: --account is required unless --name is a full ERN\n\n" << desc << std::endl;
                return 1;
            }
            request.accountId = vm["account"].as<std::string>();
            request.name = name;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "get-namespace", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("get-namespace", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listNamespaces(const std::vector<std::string> &args) const {
        po::options_description desc("eam list namespaces", kHelpLineLength);
        desc.add_options()
                ("account,a", po::value<std::string>()->required(), "account ID")
                ("prefix,p", po::value<std::string>(), "namespace name prefix")
                ("page-size,s", po::value<long>()->default_value(-1), "page size")
                ("page-index,i", po::value<long>()->default_value(-1), "page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "sort column")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-namespaces", "--account <accountId> [--prefix <prefix>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists namespaces under an account, optionally filtered by name prefix and paginated. Paginated: page-size defaults to 10, page-index to 0, sort-column to \"created\""
                                   "and sort-direction to \"asc\".",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::ListNamespacesRequest request;
        request.accountId = vm["account"].as<std::string>();
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        if (vm.contains("prefix")) {
            request.prefix = vm["prefix"].as<std::string>();
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-namespaces", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("list-namespaces", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::deleteNamespace(const std::vector<std::string> &args) const {
        po::options_description desc("eam delete namespace options", kHelpLineLength);
        desc.add_options()
                ("account,a", po::value<std::string>()->required(), "account ID")
                ("name,n", po::value<std::string>()->required(), "namespace name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "delete-namespace", "--account <accountId> --name <name>",
                                   "Deletes an existing namespace. Requires administrator privileges on the "
                                   "account, and the namespace must have no remaining user grants.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::DeleteNamespaceRequest request;
        request.accountId = vm["account"].as<std::string>();
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "delete-namespace", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("delete-namespace", response);
                return 1;
            }
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::changeNamespace(const std::vector<std::string> &args) const {
        po::options_description desc("eam change namespace options", kHelpLineLength);
        desc.add_options()
                ("namespace,n", po::value<std::string>(), "namespace to make active; if missing or empty string clears it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "change-namespace", "--namespace <name>",
                                   "Switches the active namespace for this session: validated against the "
                                   "current account (and the caller's namespace grants, unless an account "
                                   "administrator) and, on success, persisted to $HOME/.euclid/credentials. Every "
                                   "namespace-scoped command run afterward is automatically restricted to it, "
                                   "until changed again. Pass an empty string to clear it back to unscoped.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto ns = vm["namespace"].empty() ? "" : vm["namespace"].as<std::string>();

        Dto::EAM::ChangeNamespaceRequest request;
        request.ns = ns;

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);

            if (const HttpResponse response = client.Post("eam", "change-namespace", boost::json::value_from(request)); !response.IsSuccess()) {
                reportFailure("change-namespace", response);
                return 1;
            }

            auto entry = Credentials::Load();
            if (!entry.has_value()) {
                std::cerr << "error: not logged in\n";
                return 1;
            }
            entry->nameSpace = ns;
            Credentials::Save(*entry);

            std::cout << (ns.empty() ? "Namespace cleared.\n" : "Namespace set to '" + ns + "'.\n");
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }


    int EamCli::createRole(const std::vector<std::string> &args) const {
        po::options_description desc("eam create-role options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "role name, unique within your account")
                ("permission,p", po::value<std::vector<std::string> >()->multitoken()->required(),
                 "a permission the role grants, as <module>:<action>, <module>:* or *:*; repeat for several")
                ("description,d", po::value<std::string>()->default_value(""), "what the role is for");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "create-role", "--name <name> --permission <module:action>... [--description <text>]",
                                   "Creates a role in your own account: a named set of permissions, which grant-role then gives to a "
                                   "user or a user group. Every permission is checked against what the modules actually "
                                   "dispatch - see list-permissions - so a role cannot be created holding one that grants "
                                   "nothing. The six built-in roles cannot be redefined. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::CreateRoleRequest request;
        request.name = vm["name"].as<std::string>();
        request.description = vm["description"].as<std::string>();
        request.permissions = vm["permission"].as<std::vector<std::string> >();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "create-role", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("create-role", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::updateRole(const std::vector<std::string> &args) const {
        po::options_description desc("eam update-role options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "role name")
                ("permission,p", po::value<std::vector<std::string> >()->multitoken()->required(),
                 "the role's permissions after this call; repeat for several")
                ("description,d", po::value<std::string>()->default_value(""), "what the role is for");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "update-role", "--name <name> --permission <module:action>... [--description <text>]",
                                   "Replaces what a role grants. Replaces rather than merges: the role holds exactly the permissions "
                                   "given here afterwards, so one left out is taken away - which is the only way to narrow a "
                                   "role. Everyone bound to it is affected at once. Built-in roles cannot be changed. "
                                   "Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::UpdateRoleRequest request;
        request.name = vm["name"].as<std::string>();
        request.description = vm["description"].as<std::string>();
        request.permissions = vm["permission"].as<std::vector<std::string> >();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "update-role", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("update-role", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::getRole(const std::vector<std::string> &args) const {
        po::options_description desc("eam get-role options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "role name; a built-in name also works");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "get-role", "--name <name>",
                                   "Shows one role and what it grants. Your account's own role of that name, or the built-in one - "
                                   "resolved in that order, which is the order a grant resolves in, so this shows what a "
                                   "grant of that name would actually use. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::GetRoleRequest request;
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "get-role", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("get-role", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::getUser(const std::vector<std::string> &args) const {
        po::options_description desc("eam get-user options", kHelpLineLength);
        desc.add_options()
                ("user-id,u", po::value<std::string>()->required(), "id of the user");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "get-user", "--user-id <id>",
                                   "Shows one user as JSON: the account and region they belong to, whether they may log in, "
                                   "their access keys and when they were created.\n\n"
                                   "The same description \"list-users\" gives of each of its own, for one user - so what a "
                                   "listing shows and what this shows cannot drift apart.\n\n"
                                   "By user id, which is what everything else names a user with: a grant's principal, an "
                                   "application's technical identity, the userId the audit trail records. Requires "
                                   "administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::GetUserRequest request;
        request.userId = vm["user-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "get-user", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("get-user", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::getUserGroup(const std::vector<std::string> &args) const {
        po::options_description desc("eam get-user-group options", kHelpLineLength);
        desc.add_options()
                ("group,g", po::value<std::string>()->required(), "group name; a full ERN also works");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "get-user-group", "--group <name|ern>",
                                   "Shows one user group as JSON: its ERN, who is in it and when it was created.\n\n"
                                   "The same description \"list-user-groups\" gives of each of its own, for one group.\n\n"
                                   "Groups are installation-wide rather than scoped to an account, so a name identifies one "
                                   "on its own; an ERN is accepted because that is what a grant's principal carries. Requires "
                                   "administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        const auto group = vm["group"].as<std::string>();
        Dto::EAM::GetUserGroupRequest request;
        if (group.starts_with("ern:")) {
            request.ern = group;
        } else {
            request.name = group;
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "get-user-group", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("get-user-group", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listRoles(const std::vector<std::string> &args) const {
        po::options_description desc("eam list-roles options", kHelpLineLength);
        desc.add_options()
                ("prefix,x", po::value<std::string>()->default_value(""), "only roles whose name starts with this")
                ("regex", po::value<std::string>(), "only roles whose name matches this regular expression (PCRE syntax), anywhere in "
                                                    "the name unless anchored with ^ or $; built-in roles too; not together with --prefix")
                ("page-size,s", po::value<long>()->default_value(10), "maximum number of stored roles to return")
                ("page-index,i", po::value<long>()->default_value(0), "zero-based page index")
                ("sort-column,c", po::value<std::string>()->default_value("name"), "field to sort by")
                ("sort-direction,r", po::value<std::string>()->default_value("asc"), "asc or desc")
                ("no-builtin", po::bool_switch(), "leave out the built-in roles");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-roles", "[--prefix <prefix> | --regex <pattern>] [--page-size <n>] [--page-index <n>] [--no-builtin]",
                                   "Lists the roles your account can bind. The six built-in roles come first and are not paged - they "
                                   "are computed rather than stored, so there is no page to put them on - and 'total' counts "
                                   "your account's own roles. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        if (vm.contains("regex") && !vm["prefix"].as<std::string>().empty()) {
            // One search text per request: the server reads the pattern from the same field.
            std::cerr << "error: --prefix and --regex cannot be combined; anchor the expression instead: --regex '^prefix...'" << std::endl;
            return 1;
        }

        Dto::EAM::ListRolesRequest request;
        request.prefix = vm["prefix"].as<std::string>();
        if (vm.contains("regex")) {
            request.prefix = vm["regex"].as<std::string>();
            request.matchType = "regex";
        }
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();
        request.includeBuiltin = !vm["no-builtin"].as<bool>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-roles", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("list-roles", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::deleteRole(const std::vector<std::string> &args) const {
        po::options_description desc("eam delete-role options", kHelpLineLength);
        desc.add_options()
                ("name,n", po::value<std::string>()->required(), "role name");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "delete-role", "--name <name>",
                                   "Deletes one of your account's roles. Refused while any grant still names it - revoke those first, "
                                   "which 'list-grants --role <name>' lists. That is deliberate: deleting a role out from under "
                                   "its grants would leave grants that quietly do nothing. Built-in roles cannot be deleted. "
                                   "Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::DeleteRoleRequest request;
        request.name = vm["name"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "delete-role", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("delete-role", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::grantRole(const std::vector<std::string> &args) const {
        po::options_description desc("eam grant-role options", kHelpLineLength);
        desc.add_options()
                ("role,o", po::value<std::string>()->required(), "role name; a built-in name also works")
                ("principal,p", po::value<std::string>()->required(),
                 "who gets it: a user ERN or a user-group ERN - the ERN says which")
                ("namespace,e", po::value<std::vector<std::string> >()->multitoken()->default_value({"*"}, "*"),
                 "namespaces it applies in; * means every namespace of the account")
                ("resource,u", po::value<std::vector<std::string> >()->multitoken()->default_value({"*"}, "*"),
                 "ERN patterns it applies to, each exact or ending in *; * means every resource")
                ("account,a", po::value<std::string>()->default_value(""),
                 "account to grant in; your own unless given, and naming another needs administrator rights on it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "grant-role", "--role <name> --principal <ern> [--namespace <name>...] [--resource <ern>...]",
                                   "Gives a role to a user or a user group, scoped to namespaces and resources. The role and the "
                                   "principal both have to exist - a grant naming either one that does not would be inert, and "
                                   "nobody would find out until somebody was refused something they were told they had. "
                                   "Answers with the grant's id, which is what revoke-role takes. "
                                   "Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::GrantRoleRequest request;
        request.role = vm["role"].as<std::string>();
        request.accountId = vm["account"].as<std::string>();
        request.principal = vm["principal"].as<std::string>();
        request.namespaces = vm["namespace"].as<std::vector<std::string> >();
        request.resources = vm["resource"].as<std::vector<std::string> >();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "grant-role", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("grant-role", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::revokeRole(const std::vector<std::string> &args) const {
        po::options_description desc("eam revoke-role options", kHelpLineLength);
        desc.add_options()
                ("grant-id,g", po::value<std::string>()->required(), "the grant's id, as grant-role and list-grants report it");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "revoke-role", "--grant-id <id>",
                                   "Removes one grant, by its own id rather than by role and principal: the same role may be granted "
                                   "to the same principal twice with different scope, and revoking has to say which. "
                                   "'list-grants --principal <ern>' shows the ids. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::RevokeRoleRequest request;
        request.grantId = vm["grant-id"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "revoke-role", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("revoke-role", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listGrants(const std::vector<std::string> &args) const {
        po::options_description desc("eam list-grants options", kHelpLineLength);
        desc.add_options()
                ("principal,p", po::value<std::string>()->default_value(""), "a user or user-group ERN: what may they do")
                ("role,o", po::value<std::string>()->default_value(""), "a role name: who can do this")
                ("account,a", po::value<std::string>()->default_value(""),
                 "account to look in; your own unless given, and naming another needs administrator rights on it")
                ("page-size,s", po::value<long>()->default_value(0), "how many to return; 0 is all of them")
                ("page-index,i", po::value<long>()->default_value(0), "zero-based page, applied when --page-size is set")
                ("sort-column,c", po::value<std::string>()->default_value("principal"), "sort column: principal, role, accountId or created")
                ("sort-direction,d", po::value<std::string>()->default_value("asc"), "sort direction (asc|desc)");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "list-grants",
                                   "[--principal <ern>] [--role <name>] [--account <id>] [--page-size <n>] [--page-index <n>] [--sort-column <column>] [--sort-direction <direction>]",
                                   "Lists grants: by principal, by role, or - giving neither - everything granted in your "
                                   "account, which is what an overview wants. Note that --principal shows that principal's "
                                   "own grants and not those "
                                   "of the groups it belongs to, which is a different question; check-permission answers the "
                                   "combined one. Requires administrator privileges.\n\n"
                                   "Paged with --page-size, which defaults to 0 and returns everything. \"total\" is always "
                                   "how many grants match, not how many this page holds, so it is what says whether there "
                                   "is another page. The whole-account listing is the one that grows: it is one row per "
                                   "principal per role.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::ListGrantsRequest request;
        request.principal = vm["principal"].as<std::string>();
        request.role = vm["role"].as<std::string>();
        request.accountId = vm["account"].as<std::string>();
        request.pageSize = vm["page-size"].as<long>();
        request.pageIndex = vm["page-index"].as<long>();
        request.sortColumn = vm["sort-column"].as<std::string>();
        request.sortDirection = vm["sort-direction"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-grants", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("list-grants", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::checkPermission(const std::vector<std::string> &args) const {
        po::options_description desc("eam check-permission options", kHelpLineLength);
        desc.add_options()
                ("user,u", po::value<std::string>()->required(), "the user to ask about")
                ("target,t", po::value<std::string>()->required(), "module, e.g. ens")
                ("action,a", po::value<std::string>()->required(), "action, e.g. publish-message")
                ("namespace,e", po::value<std::string>()->default_value(""), "namespace to ask about; empty is the account root")
                ("resource,r", po::value<std::string>()->default_value(""), "the resource, for actions that name one");

        if (IsHelpRequest(args)) {
            return PrintActionHelp("eam", "check-permission", "--user <userId> --target <module> --action <action> [--namespace <name>] [--resource <ern>]",
                                   "Asks whether a user would be allowed to do something, and says why. Answers with the verdict, the "
                                   "reason, and the role whose grant decided it - counting the grants of every group the user "
                                   "belongs to, the way a real request would. Requires administrator privileges.",
                                   desc);
        }

        po::variables_map vm;
        try {
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        } catch (const po::error &ex) {
            std::cerr << "error: " << ex.what() << "\n\n" << desc << std::endl;
            return 1;
        }

        Dto::EAM::CheckPermissionRequest request;
        request.userId = vm["user"].as<std::string>();
        request.target = vm["target"].as<std::string>();
        request.action = vm["action"].as<std::string>();
        request.nameSpace = vm["namespace"].as<std::string>();
        request.resourceErn = vm["resource"].as<std::string>();

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "check-permission", boost::json::value_from(request));

            if (!response.IsSuccess()) {
                reportFailure("check-permission", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }

    int EamCli::listPermissions(const std::vector<std::string> &args) const {

        if (IsHelpRequest(args)) {
            po::options_description desc("eam list-permissions options", kHelpLineLength);
            return PrintActionHelp("eam", "list-permissions", "",
                                   "Lists every permission a role can hold, as <module>:<action>. Generated from what the "
                                   "modules actually dispatch, so it is exactly what can be granted - and the two modules "
                                   "that are never grantable, emd and emm, are named separately rather than silently "
                                   "missing. Readable by anybody logged in: it is the vocabulary, not anybody's access.",
                                   desc);
        }

        try {
            const HttpClient client(_endpoint, _authentication, _caCertPath);
            const HttpResponse response = client.Post("eam", "list-permissions", boost::json::object{});

            if (!response.IsSuccess()) {
                reportFailure("list-permissions", response);
                return 1;
            }

            Core::WriteJson(std::cout, response.body, _pretty);
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "error: " << ex.what() << std::endl;
            return 1;
        }
    }


}