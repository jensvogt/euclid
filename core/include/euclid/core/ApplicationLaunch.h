// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

// Boost includes
#include <boost/json.hpp>
#include <boost/log/trivial.hpp>

namespace Euclid::Core {

    /**
     * @brief What starting an application on a host takes, once: the command line, whether the
     * artifact on disk is the one to run, and the credentials file the process reads.
     *
     * @par Why this is one place
     * Two things start applications - the manager for the ones it runs itself, and euclid-wrk for
     * the ones placed on a node - and until this existed each had its own copy of every rule here.
     * The copies drifted the way copies do: the worker started PYTHON and NODEJS as jars, never made
     * a BINARY executable, kept running the old build after a redeploy, fetched every artifact in
     * one call whatever its size, and named the credentials file differently. An application has to
     * start the same way whichever host it lands on, and the only reliable way to keep that true is
     * for there to be one rule. See docs/worker-nodes.md §13.
     *
     * @par What is deliberately not here
     * Anything that needs the database or the signing secret's holder to decide: which user an
     * application runs as, which namespace it resolves names in, its environment. Those are the
     * master's, and a worker is told them. What is here is what both sides do with the answer -
     * which is also what lets it live in core, which a worker links and the database does not.
     *
     * @author jensvogt47\@gmail.com
     */
    namespace Launch {

        /**
         * @brief Where a host keeps the interpreter for one runtime.
         *
         * @par
         * Called with the runtime's key - "java", "java21", "java25", "python", "nodejs" - and the
         * interpreter to use when the host was told nothing. Each side reads its own configuration
         * through it: the manager `euclid.modules.eap.runtimes.<key>`, a worker
         * `euclid.worker.runtimes.<key>`. Which configuration is not this rule's business; what to
         * do with the answer is.
         */
        using Interpreter = std::function<std::string(const std::string &key, const std::string &fallback)>;

        /**
         * @brief The configuration key a runtime's interpreter is named under: its name in lower
         * case, or empty for BINARY and anything unknown, which have no interpreter.
         */
        [[nodiscard]] std::string RuntimeKey(const std::string &runtime);

        /**
         * @brief Whether an application of this type runs to completion.
         *
         * @par
         * Takes the type as the word it arrives as, for the same reason InterpreterPrefix() takes
         * the runtime that way: a worker links this library and not the database one, so it cannot
         * see Entity::EAP::ApplicationType and has only the string the master sent. One definition
         * of what "JOB" means, rather than a literal compared in two places that could drift.
         *
         * @par
         * Anything else - including the empty string a master too old to send the field leaves -
         * is long-running. That is the safe direction: being wrong this way restarts an
         * application that need not have been, where the other way a service quietly stops being
         * restarted at all.
         *
         * @param type the application's type as EAP spells it, e.g. "JOB" or "PROCESS".
         * @return true only for a job.
         */
        [[nodiscard]] bool IsJob(const std::string &type);

        /**
         * @brief The interpreter a runtime's artifact is handed to, and the arguments before it.
         *
         * @par
         * java -jar for the three Java runtimes, python3 for PYTHON, node for NODEJS, nothing for
         * BINARY. "java21" and "java25" are not names any distribution ships, deliberately: a host
         * asked for a version it was never told the location of fails to exec with the version in
         * the message, rather than starting the jar under some other JDK.
         *
         * @par
         * Only the interpreter is ever configurable, never the arguments - "-jar" is how a jar is
         * started, not a preference, and a host that could change it could produce a command line
         * that cannot work.
         *
         * @param runtime the runtime's name, as EAP stores it ("JAVA21", "BINARY", ...).
         * @return the interpreter and its leading arguments; empty when the artifact is its own
         * command.
         */
        [[nodiscard]] std::vector<std::string> InterpreterPrefix(const std::string &runtime);

        /**
         * @brief The command line an application is started with: executable first.
         *
         *   - a command the application names is the executable, the artifact its first argument,
         *     and overrides the runtime;
         *   - otherwise the runtime's interpreter, from @p interpreter, then its leading arguments,
         *     then the artifact;
         *   - BINARY and anything unknown is the artifact itself.
         *
         * The application's arguments follow in every case - after the artifact, so for a jar
         * they are the application's own and never reach the JVM. Options for the interpreter
         * itself go in @p interpreterOptions, between it and its leading arguments:
         * `java -XX:MaxRAMPercentage=75 -jar app.jar --profile x`. Ignored when the application
         * names its own command, whose argument order is its own business.
         *
         * @return the command line; never empty.
         */
        [[nodiscard]] std::vector<std::string> CommandLine(const std::string &runtime, const std::string &command,
                                                           const std::string &artifact,
                                                           const std::vector<std::string> &arguments,
                                                           const Interpreter &interpreter,
                                                           const std::vector<std::string> &interpreterOptions = {});

        /**
         * @brief The open-file limit to start an instance with: @p wanted, but never above
         * @p hardLimit - an unprivileged process cannot raise its hard limit, and asking would
         * fail the whole setrlimit. 0 when @p wanted is 0 or less, which leaves the inherited
         * limit alone. docs/resource-limits.md step 7.
         */
        [[nodiscard]] long long OpenFileLimit(long long wanted, long long hardLimit);

        /**
         * @brief How many files a process has open, from /proc/<pid>/fd. Empty off Linux, or when
         * the directory cannot be read - another user's process.
         */
        [[nodiscard]] std::optional<long> CountOpenFiles(int pid);

        /**
         * @brief Whether a runtime is started by a JVM: JAVA, JAVA21, JAVA25.
         */
        [[nodiscard]] bool IsJavaRuntime(const std::string &runtime);

        /**
         * @brief Whether a list of JVM options already says how large the heap may be: -Xmx,
         * -XX:MaxHeapSize, -XX:MaxRAMPercentage, -XX:MaxRAM or -XX:MaxRAMFraction.
         */
        [[nodiscard]] bool NamesHeapSize(const std::vector<std::string> &options);

        /**
         * @brief The heap flag to start a JVM with under a memory limit - docs/resource-limits.md §6.
         *
         * @par Why
         * A JVM in a cgroup with memory.max sizes its heap from the limit rather than from the
         * host - but to MaxRAMPercentage of it, which defaults to 25. Under a 2 GiB limit that is a
         * 512 MiB heap, and an application that ran fine unlimited dies of OutOfMemoryError with
         * three quarters of its allowance untouched: the limit made it fail in a way it never did.
         *
         * @par When not
         * Nothing is added - and the caller says so - when:
         *   - the runtime is not a JVM, or the application names its own command;
         *   - no limit is enforced on this instance. This matters most: without a limit the JVM reads
         *     the whole host, and 75% of a host is far worse than 25%;
         *   - the deployment already sizes the heap, in JAVA_TOOL_OPTIONS, JDK_JAVA_OPTIONS or
         *     _JAVA_OPTIONS - what the deployment says explicitly wins;
         *   - @p percent is outside 1..100, which switches this off.
         *
         * @param runtime the runtime's name ("JAVA25", ...)
         * @param command the application's own command, if it names one
         * @param environment the instance's environment, where JVM options may already be set
         * @param memoryLimitMb the limit enforced on the instance, or 0 when none is
         * @param percent the MaxRAMPercentage to give it
         * @return the option to add, or empty
         */
        [[nodiscard]] std::optional<std::string> JavaHeapOption(const std::string &runtime, const std::string &command,
                                                                const std::map<std::string, std::string> &environment,
                                                                long memoryLimitMb, long percent);

        /**
         * @brief One runtime this host is configured for but could not actually start.
         */
        struct UnusableRuntime {
            /** @brief The runtime's key, as it is named in the configuration: "java25". */
            std::string runtime;

            /** @brief What it resolves to here, which is the runtime's own name when nothing named a path. */
            std::string command;

            /** @brief Why it cannot be run, as a phrase to put after @ref command in a message. */
            std::string reason;
        };

        /**
         * @brief The runtimes this host cannot start, for saying so before an application needs one.
         *
         * @par
         * An interpreter nobody configured is not found out until an application is started with it,
         * and then only as exit 127 - a message about a runtime arriving minutes or days after the
         * mistake, on whichever host happened to be given the application. Asked at startup instead,
         * the same mistake is a line in the log of the host that has it, next to everything else
         * that host got told.
         *
         * @par
         * An interpreter named rather than located - "python3", "node", and the "java" default - is
         * looked for on the PATH, because that is where a host that configured nothing keeps them and
         * finding one there is not a misconfiguration. Anything holding a separator is a path, and is
         * checked as one.
         *
         * @par
         * Says nothing about BINARY, which is its own command and has no interpreter to name.
         *
         * @param interpreter how this host resolves a runtime's key - see Interpreter.
         * @return one entry per unusable runtime, empty when every one of them can be started.
         */
        [[nodiscard]] std::vector<UnusableRuntime> UnusableRuntimes(const Interpreter &interpreter);

        /**
         * @brief One runtime this host is configured for, and what it resolves to here.
         */
        struct ConfiguredRuntime {
            /** @brief The runtime's key, as it is named in the configuration: "java25". */
            std::string runtime;

            /** @brief What it resolves to here, which is the runtime's own name when nothing named a path. */
            std::string command;
        };

        /**
         * @brief Every runtime that has an interpreter, with the command this host resolves it to -
         * the list @ref UnusableRuntimes checks, for whoever wants to ask more of each than whether it
         * is there.
         *
         * @param interpreter how this host resolves a runtime's key - see Interpreter.
         */
        [[nodiscard]] std::vector<ConfiguredRuntime> ConfiguredRuntimes(const Interpreter &interpreter);

        /**
         * @brief What an interpreter says its version is: the first line "<command> --version" writes.
         *
         * @par
         * Run rather than inferred from the path, because a path says what somebody meant to install
         * and the interpreter says what is there - a java21 entry pointing at a JDK that was since
         * upgraded in place, or at the wrong architecture's build, only shows up by asking it. Every
         * interpreter euclid runs answers "--version" on standard output: java (9 and later), python3
         * and node.
         *
         * @par
         * Bounded by @p timeout, after which the process is killed: this is asked at a worker's start,
         * and an interpreter that hangs must not keep the worker from starting.
         *
         * @param command the interpreter, a path or a name to look up on the PATH.
         * @param timeout how long to wait for it to answer.
         * @return the first non-empty line it wrote, trimmed; nothing when it could not be started,
         *         did not answer in time, or wrote nothing.
         */
        [[nodiscard]] std::optional<std::string> RuntimeVersion(const std::string &command, std::chrono::milliseconds timeout);

        /**
         * @brief Whether the file on disk is the object, byte for byte, so nothing needs fetching.
         *
         * @par
         * By content rather than size, because a rebuild landing on the same byte count - a changed
         * string literal of equal length is enough - would otherwise go on running the previous
         * build with everything about the deployment looking correct. Size is the fallback for an
         * object stored before its md5 was recorded; neither known means fetch.
         *
         * @param path the local copy.
         * @param md5Sum the object's content hash as ESM recorded it.
         * @param size the object's size as ESM recorded it.
         */
        [[nodiscard]] bool ArtifactIsCurrent(const std::filesystem::path &path, const std::string &md5Sum, long size);

        /**
         * @brief Makes a fetched artifact runnable, if it is what gets exec'd.
         *
         * @par
         * A BINARY or RUST artifact arrives as a plain object with no mode bits worth speaking of.
         * Nothing to do for anything else, or for one that names its own command - the command is
         * what runs, and the artifact is its argument. A no-op on Windows, which has no exec bit.
         */
        void PrepareArtifact(const std::filesystem::path &path, const std::string &runtime, const std::string &command);

        /**
         * @brief The TCP port an instance's own HTTP listener is given, from a range the host set
         * aside for applications; 0 when it set none, or every port in it is taken.
         *
         * @par
         * Only applications need one: several instances of one share a host, so a port named in the
         * application's own configuration is bound by whichever starts first and refused to every
         * other. Handed out from a range rather than left to the kernel because it has to be
         * knowable afterwards - the gateway routes to it, and a port the kernel picked is written
         * down nowhere. The process is told it as EUCLID_HTTP_PORT.
         *
         * @par
         * A slot that already holds one keeps it, so a restart lands on the same port and nothing
         * pointed at the instance has to be told. Nothing outside the range is ever handed out: a
         * port the operator did not set aside may belong to something else on the host.
         *
         * @param held the ports already handed out on this host, by instance id.
         * @param instanceId the slot asking.
         * @param first,last the range, inclusive.
         */
        [[nodiscard]] int PickHttpPort(const std::map<std::string, int> &held, const std::string &instanceId, long first, long last);

        /**
         * @brief The log channel an application's own output is re-emitted on: "app.<runtimeName>".
         *
         * @par
         * What makes its output something an operator can turn down or off by itself - in
         * euclid.logging.channels, or with eap set-log-level - which matters because one talkative
         * application otherwise buries everything euclid has to say. The same channel on every host,
         * so the level set for an application applies wherever it runs.
         */
        [[nodiscard]] std::string OutputChannel(const std::string &runtimeName);

        /**
         * @brief What euclid knows about the process a line came from and the line itself does not
         * say: the service, the namespace, the account, as a JSON object for LogStream::LogVerbatim.
         *
         * @par
         * One index holds every namespace of an installation, so this is what tells development's
         * output from production's - an applicationId does not, being unique only within
         * (account, namespace).
         */
        [[nodiscard]] std::string OutputFields(const std::string &runtimeName, const std::string &nameSpace, const std::string &accountId);

        /**
         * @brief Escapes ASCII control bytes, other than tab, as \\xHH.
         *
         * @par
         * A child's output is not trusted content. It can carry raw bytes from a misbehaving
         * dependency, and journalctl -o cat prints a message unescaped, so a raw ESC byte becomes a
         * terminal escape sequence on whatever terminal later views the log. Every other log line
         * goes through Boost.Log's formatter, which escapes on its way; a child's line is written
         * verbatim by design, so it is the one path that needs its own guard.
         */
        [[nodiscard]] std::string SanitizeOutput(const std::string &raw);

        /**
         * @brief A line of an application's JSON output, translated into euclid's terms.
         */
        struct ApplicationRecord {

            /**
             * @brief What the record says - its "message" (or "msg"); the whole line if it has none.
             */
            std::string message;

            /**
             * @brief The level it was written at, if it said one euclid understands.
             */
            std::optional<boost::log::trivial::severity_level> severity;

            /**
             * @brief When it was written, in UTC with milliseconds and a Z; empty if it did not say
             * in a form euclid reads, and the record then takes the moment euclid read it.
             */
            std::string timestamp;

            /**
             * @brief Everything else, under ECS names: log.logger, process.thread.name,
             * error.stack_trace, log.origin.*, fields the application already wrote in ECS, and
             * the rest under labels.*.
             */
            boost::json::object fields;
        };

        /**
         * @brief Reads one line of output as an application's JSON log record.
         *
         * @par
         * An application that logs JSON has said what its record means, and euclid records it as
         * one of its own rather than as a string of text: the message becomes the record's
         * message, the level its severity, the timestamp its moment - from wherever the format
         * keeps them: Logback's Logstash encoder and Spring Boot's "logstash" format ("level",
         * "logger_name", "thread_name", "stack_trace", "caller_*"), ECS ("log.level", "log.logger",
         * nested or dotted), Python's JSON formatters ("levelname", "name", "asctime").
         *
         * @par
         * Whatever else it carries is the application's own and goes under "labels.", never at the
         * top level - so one schema reaches the collector whoever logged, and no field name an
         * application picks can collide with euclid's ("service" next to "service.name" made
         * OpenSearch refuse every record of the PIM services).
         *
         * @return the record, or nothing if the line is not a JSON object
         */
        [[nodiscard]] std::optional<ApplicationRecord> ParseApplicationRecord(const std::string &line);

        /**
         * @brief The severity a line of a child's output is recorded at.
         *
         * @par
         * An application that logs JSON has already said what its record means - "level", with
         * Logback's and SLF4J's spellings understood - and taking its word for it is what makes a
         * channel level worth setting. One that logs text has usually said it too, among the first
         * words of the line ("... [main] DEBUG d.l.p.Client : ..."), and is taken at that word -
         * in capitals, within the first six words. Otherwise the pipe decides: stderr is an error,
         * so a channel left at "error" still shows what went wrong, and stdout is info.
         *
         * @par
         * Without that, every line of a text-logging application was info - its DEBUG lines
         * included, which no channel level could then turn off.
         */
        [[nodiscard]] boost::log::trivial::severity_level OutputSeverity(const std::string &line, bool fromStderr);

        /**
         * @brief The same, for a line that may continue the one before it.
         *
         * @par
         * A stack frame, a "Caused by:", anything indented carries no level of its own and is
         * recorded at @p previous - the level of the line it continues - so an ERROR and its trace
         * stay together under one level.
         *
         * @param previous the severity the previous line of the same pipe was recorded at, if any
         */
        [[nodiscard]] boost::log::trivial::severity_level OutputSeverity(const std::string &line, bool fromStderr,
                                                                         std::optional<boost::log::trivial::severity_level> previous);

        /**
         * @brief Records one line of a child's output on @p channel: sanitised, at its own severity,
         * verbatim, with @p fields.
         *
         * @par
         * What both the manager and a worker do with every line they drain from a process's pipes.
         * Reading the pipe is theirs - it is a different call on Windows - and what a line becomes
         * is this.
         */
        void EmitOutput(const std::string &channel, const std::string &line, bool fromStderr, const std::string &fields);

        /**
         * @brief The same, for one of a sequence of lines from the same pipe: @p previous is the
         * severity the line before was recorded at, and is set to this line's - see the
         * three-argument OutputSeverity(). Keep one per pipe.
         */
        void EmitOutput(const std::string &channel, const std::string &line, bool fromStderr, const std::string &fields,
                        std::optional<boost::log::trivial::severity_level> &previous);

        /**
         * @brief Which instance a line of output came from - what ApplicationLogTap keys its rings
         * and its watches by.
         *
         * @par
         * The channel and fields say which application wrote a line, which is what the main log
         * needs; a live viewer watches one instance of it, and only the code draining that
         * instance's pipe knows which one that is.
         */
        struct OutputOrigin {
            std::string runtimeName;
            std::string instanceId;
        };

        /**
         * @brief The same, and also recorded in ApplicationLogTap under @p origin - at the line's
         * own level, whatever the channel's level lets through to the log files. What the manager
         * and a worker call for an application instance's output; a euclid module's output has no
         * viewer and goes through the overload above.
         */
        void EmitOutput(const std::string &channel, const std::string &line, bool fromStderr, const std::string &fields,
                        std::optional<boost::log::trivial::severity_level> &previous, const OutputOrigin &origin);

        /**
         * @brief What the credentials file is called in an application's directory.
         *
         * @par
         * One name on every host. An application finds it through EUCLID_CREDENTIALS_FILE rather
         * than by name, but an operator looking for it on a node should not need to know which
         * kind of host they are on.
         */
        inline constexpr const char *CredentialsFileName = "credentials";

        /**
         * @brief How long issued credentials are good for: `euclid.modules.eap.credentials-ttl-seconds`,
         * an hour by default, never under a minute.
         *
         * @par
         * Short enough that a token lifted out of a process is worth little, long enough that the
         * rewrite is a rare event. The floor is there because the refresh happens at half-life: a
         * TTL of a few seconds would have every holder rewriting on every tick.
         */
        [[nodiscard]] std::chrono::seconds CredentialsTtl();

        /**
         * @brief The gateway endpoint an application calls back in on, from the master's
         * `euclid.gateway.*` configuration.
         */
        [[nodiscard]] std::string GatewayEndpoint();

        /**
         * @brief What only the host starting a process can say about it, added to the environment
         * its definition describes.
         *
         * @par
         * The other half of Database::Entity::EAP::ApplicationEnvironment(). These are the host's
         * because they differ by host: the gateway is "localhost" from the manager and an address
         * from a node, the certificate to trust is a path on this disk, and so is the credentials
         * file. Each host passes its own; nothing here is read from configuration, so a worker and
         * the manager cannot accidentally hand an application the other's view.
         *
         * @param environment the definition's half; these overwrite anything of the same name.
         * @param endpoint the gateway, as this host reaches it. Exported twice - EUCLID_ENDPOINT,
         * and EUCLID_BASE_URL, the name the SDKs bind (euclid-spring reads euclid.base-url).
         * @param caCertPath the certificate to trust for that endpoint; left out when empty, since a
         * variable naming no usable file is worse than none - an SDK finding nothing can still fall
         * back to the system trust store.
         * @param credentialsFile where this host writes the application's credentials.
         */
        void AddHostEnvironment(std::map<std::string, std::string> &environment, const std::string &endpoint,
                                const std::string &caCertPath, const std::string &credentialsFile);

        /**
         * @brief Who credentials are being issued for.
         */
        struct Principal {
            std::string userId;
            std::string accountId;
            std::string region;
            /**
             * @brief Sent by the application's client as x-euclid-namespace, which is what lets it
             * name a queue, topic or bucket rather than spell out a full ERN.
             */
            std::string nameSpace;
        };

        /**
         * @brief Mints the credentials blob an application reads: a bearer token for the principal,
         * when it stops being valid, and where to present it.
         *
         * @par
         * The master's alone - it signs with the installation's secret, which a worker never holds.
         * The manager writes the result for its own applications; EAP hands it to a worker for
         * one placed on a node. The same blob either way, so the same file and the same refresh rule.
         */
        [[nodiscard]] boost::json::object IssueCredentials(const Principal &principal);

        /**
         * @brief When a credentials blob stops being valid; nothing if it does not say.
         */
        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> CredentialsExpiry(const boost::json::value &credentials);

        /**
         * @brief The expiry of the credentials file at @p path; nothing if it is missing,
         * unreadable or says no expiry - each of which means "write it again".
         */
        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> ReadCredentialsExpiry(const std::filesystem::path &path);

        /**
         * @brief When credentials should next be replaced: halfway through what is left of their
         * life, so a holder always has at least that long in hand however unluckily a tick lands.
         *
         * @param expiresAt when they stop being valid.
         * @param issuedAt when they were written.
         * @return issuedAt itself for credentials already expired - replace them now.
         */
        [[nodiscard]] std::chrono::system_clock::time_point RefreshAt(std::chrono::system_clock::time_point expiresAt,
                                                                      std::chrono::system_clock::time_point issuedAt);

        /**
         * @brief Writes a credentials blob to @p path, readable by its owner only.
         *
         * @par
         * Written beside the target and renamed into place, so a process reading the file never
         * sees half of one: rename() within a directory is atomic, a rewrite in place is not. The
         * mode is set before the rename, so there is no moment at which the token is readable by
         * anybody else.
         *
         * @return false when it could not be written; whatever was there before is left alone.
         */
        [[nodiscard]] bool WriteCredentials(const std::filesystem::path &path, const boost::json::value &credentials);

    }// namespace Launch

}// namespace Euclid::Core
