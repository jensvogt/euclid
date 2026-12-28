// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Euclid includes
#include <EsmServer.h>
#include <ObjectFileCheck.h>
#include <StorageDirs.h>

#include <euclid/core/ArchiveZip.h>

#include <euclid/database/entity/eap/InfrastructureApply.h>
#include <euclid/database/PeriodicClaim.h>
#include <euclid/database/BackgroundWork.h>
#include <euclid/database/entity/eqs/MessagePriority.h>

#include "euclid/dto/esm/AddBucketTagRequest.h"
#include "euclid/dto/esm/DeleteBucketTagRequest.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace Euclid::ESM {

    namespace beast = boost::beast;
    namespace http = beast::http;

    // ── Helpers ──────────────────────────────────────────────────────────────

    namespace {
        // Looks up the caller identity resolved by EsmServer::Authenticate(), by user ID.
        // Distinguishing an expired token lets handlers return a more specific error than a plain 401.
        struct AuthResult {
            std::optional<Database::Entity::EAM::User> user;
            bool tokenExpired{false};
            std::string denialReason;
            // The subject verified but names nobody this installation knows - distinct from a
            // credential that did not verify, which is what unauthorized() would otherwise report.
            bool unknownSubject{false};
        };

        // Timer/counter names shared by every handler below - one series per action, labeled
        // "method"=<action>, e.g. name="queues-service-time" labelName="method" labelValue="send-message".
        constexpr auto kServiceTimer = "esm-service-time";
        constexpr auto kServiceCounter = "esm-service-count";

        // Fallback for "euclid.modules.esm.data-dir", matching the default in dist/etc/euclid*.json.
#ifdef _WIN32
        constexpr auto kDefaultDataDir = R"(C:\Program Files\euclid\data\esm)";
#else
        constexpr auto kDefaultDataDir = "/usr/local/euclid/data/esm";
#endif

        // Fallback for "euclid.modules.esm.archive-dir": where ARCHIVED objects' files are moved.
#ifdef _WIN32
        constexpr auto kDefaultArchiveDir = R"(C:\Program Files\euclid\data\esm-archive)";
#else
        constexpr auto kDefaultArchiveDir = "/usr/local/euclid/data/esm-archive";
#endif

        // Name of the per-upload file recording the upload's target bucket/key, written by
        // create-upload and read back by upload-part/complete-upload. Its presence also marks a
        // storage under .../uploads/ as a valid, still-open upload.
        constexpr auto kUploadMetaFile = "upload.json";

        // Directory a multipart upload's parts are staged in until the upload is completed or aborted.
        std::filesystem::path uploadDirFor(const std::string &uploadId) {
            const auto dataDir = Core::Configuration::instance().getOr<std::string>("euclid.modules.esm.data-dir", kDefaultDataDir);
            return std::filesystem::path(dataDir) / "uploads" / uploadId;
        }

        // Name of the per-download file recording the object being downloaded, written by
        // create-download and read back by download-part/complete-download. Mirrors kUploadMetaFile,
        // but records where to read parts *from* (an existing object's internalName) rather than
        // where to write them to.
        constexpr auto kDownloadMetaFile = "download.json";

        // Directory a multipart download's metadata is staged in until the download is completed or aborted.
        // Whether a client-supplied upload or download ID is one ESM could have issued: a UUID in
        // its canonical form, which is all create-upload and create-download ever hand out. Checked
        // before the ID is joined onto a path. Without it the ID is a path fragment the caller
        // chooses, and complete-download's remove_all() of "../objects" is the object store.
        bool IsTransferId(const std::string &id) {
            if (id.size() != 36) return false;
            for (std::size_t i = 0; i < id.size(); ++i) {
                const char c = id[i];
                if (i == 8 || i == 13 || i == 18 || i == 23) {
                    if (c != '-') return false;
                } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                    return false;
                }
            }
            return true;
        }

        std::filesystem::path downloadDirFor(const std::string &downloadId) {
            const auto dataDir = Core::Configuration::instance().getOr<std::string>("euclid.modules.esm.data-dir", kDefaultDataDir);
            return std::filesystem::path(dataDir) / "downloads" / downloadId;
        }

        // Zero-padded so lexicographic storage-listing order matches numeric part order.
        std::string partFileName(const long partNumber) {
            std::ostringstream oss;
            oss << "part-" << std::setw(10) << std::setfill('0') << partNumber;
            return oss.str();
        }

        // Magic-byte sniffing only needs a small prefix of the file, not the whole thing - libmagic
        // itself only ever looks at the first few hundred bytes of whatever buffer it's given, so
        // reading more than this would just be wasted I/O against what can be a multi-GB assembled
        // object.
        constexpr std::size_t kContentTypeSniffBytes = 2000;

        // How much of a part file is read at a time while assembling a multipart upload that has
        // to be encrypted as it goes, where the assembled plaintext must never be a file.
        constexpr std::size_t kAssemblyBufferSize = 64 * 1024;

        // Removes an object file that was being written when something went wrong. Its internal
        // name is freshly minted and no database row points at it yet, so what is left behind is
        // an unreferenced fragment nothing will ever come back for.
        //
        // An empty path is nothing to remove: the failure happened before the file had a place to
        // be, which the background assembly pass in complete-upload can report.
        void discardPartialObject(const std::filesystem::path &path) {
            if (path.empty()) return;
            std::error_code ec;
            if (std::filesystem::remove(path, ec); ec) {
                log_warning << "Could not remove partially written object, path: " << path.string() << ", error: " << ec.message();
            }
        }

        // Forces a finished object file onto the disk before anything records it as stored - see
        // Core::DirUtils::SyncFile(). A file the record outlives is what a crash used to leave:
        // a row saying COMPLETED with a size and an MD5, and an empty file behind it.
        bool persistObjectFile(const std::filesystem::path &path, const std::string &what) {
            std::error_code ec;
            if (Core::DirUtils::SyncFile(path, ec)) return true;
            log_error << "ESM could not sync object file to disk, " << what << ", path: " << path.string() << ", error: " << ec.message();
            return false;
        }

        // Determines a content type by sniffing the object's first bytes, for the callers that
        // have those bytes in hand - a single-request upload, or a multipart one being assembled -
        // rather than a file to read them out of. An encrypted object has no such file: sniffing
        // what is on disk would describe the ciphertext, which is the same shapeless bytes for
        // every object there is.
        //
        // The key is consulted only when those bytes turn out to describe no format at all - see
        // Core::ContentTypeUtils::detect(), and note that a prefix of a JSON document is exactly
        // that case.
        std::string contentTypeForBuffer(const std::string_view data, const std::string &key) {
            return Core::ContentTypeUtils::detect(std::string(data.substr(0, std::min(data.size(), kContentTypeSniffBytes))), key);
        }

        // The same, for an object that is on disk in the clear: the first kContentTypeSniffBytes
        // bytes of the assembled file, and its key where they say nothing. Deliberately the same
        // prefix the encrypted path can sniff, so that identical content stored in an encrypted
        // and an unencrypted bucket is not described two different ways.
        std::string contentTypeForFile(const std::filesystem::path &path, const std::string &key) {
            std::ifstream file(path, std::ios::binary);
            if (!file.is_open()) return "application/octet-stream";

            std::string prefix(kContentTypeSniffBytes, '\0');
            file.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
            prefix.resize(static_cast<std::size_t>(file.gcount()));

            return Core::ContentTypeUtils::detect(prefix, key);
        }
    } // namespace

    static AuthResult authenticate(const request<string_body> &req) {
        const auto auth = EsmServer::Authenticate(req);
        if (!auth.subject.has_value()) {
            return {.user = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason};
        }

        // Resolved rather than looked up by user ID: kSystemPrincipal is a constant and not a row,
        // so a lookup finds nothing for euclid's own inter-module traffic - which the gate has
        // already allowed by the time this runs. See Database::ResolveCaller.
        auto user = Database::ResolveCaller(*auth.subject, req);
        const auto unknown = !user.has_value();
        return {.user = std::move(user), .unknownSubject = unknown};
    }

    static response<string_body> unauthorized(const request<string_body> &req, const AuthResult &auth) {
        return EsmServer::Unauthorized(req, {.subject = std::nullopt, .tokenExpired = auth.tokenExpired, .denialReason = auth.denialReason, .unknownSubject = auth.unknownSubject});
    }

    // Whether this caller was given this bucket, checked once a handler knows which bucket the
    // request is actually about - the account and namespace were settled before it ran, but which
    // bucket inside them is named in a body or a header only the handler understands.
    // Fills in the caller identity every response DTO inherits from BaseDto and serialises as a
    // nested "metadata" object - as EQS does. Resolved from the authenticated user rather than from
    // anything the request said it was.
    static void applyMetadata(Dto::BaseDto &response, const Database::Entity::EAM::User &user) {
        response.user = user.userId;
        response.accountId = user.accountId;
        response.region = user.region;
    }

    static std::optional<response<string_body> > denyUngrantedBucket(const request<string_body> &req, const AuthResult &auth, const std::string &bucketErn) {

        if (!auth.user.has_value()) return std::nullopt;

        // The role model's Grant::resources, which is the only thing that answers this now: the
        // per-user resourceGrants list this used to read is gone.

        if (auto refusal = EsmServer::AuthorizeResource(req, bucketErn)) {
            log_warning << "ESM resource denied, userId: " << auth.user->userId << ", bucketErn: " << bucketErn;
            return refusal;
        }
        return std::nullopt;
    }

    // The account a request is made in: the header, which authenticate() has already checked is
    // one this caller may use - every handler authenticates before it reads anything else. It is
    // optional though (see Core::HttpActionServer's CheckScope), and an empty account would build
    // an ERN with a hole in it that matches nothing, so a single-account installation's configured
    // id stands in for it.
    static std::string callerAccountId(const request<string_body> &req) {
        auto accountId = std::string(req["x-euclid-account-id"]);
        if (!accountId.empty()) return accountId;

        // has() first: getArray() throws on a missing key. Only when exactly one account is
        // configured - with several there is no way to tell which was meant, and a guess would
        // resolve the name into somebody else's account.
        if (const auto &cfg = Core::Configuration::instance(); cfg.has("euclid.account-ids")) {
            if (const auto configured = cfg.getArray<std::string>("euclid.account-ids"); configured.size() == 1) {
                return configured.front();
            }
        }
        return accountId;
    }

    // The bucket named by the x-euclid-bucket-ern header, resolved the same way a body field is.
    //
    // put-object and get-object carry their payload as the request body, so they have no JSON to
    // rewrite and never reach ParseJsonBody's rewriter. Without this a name would work for every
    // ESM action except the two that actually move bytes, which is the worst place for the rule
    // to have an exception.
    static std::string bucketErnHeader(const request<string_body> &req) {
        return Core::resolveErn("esm", "bucket", callerAccountId(req), std::string(req["x-euclid-namespace"]),
                                std::string(req["x-euclid-bucket-ern"]));
    }

    // ── Encryption at rest ───────────────────────────────────────────────────
    // A bucket names the EKM key the next object written to it is encrypted under; an object names
    // the key its bytes are actually under. Those are two different facts and both are needed: the
    // bucket's answers "what happens to this upload", the object's answers "how is this file read
    // back", and they disagree for every object stored before encryption was enabled on the bucket
    // and for every object still under a key that has since been rotated. Reading follows the
    // object, writing follows the bucket, and nothing here ever assumes the two agree.
    namespace {

        // The key an object read or write should use, or the reason it cannot happen.
        struct KeyLookup {
            // Raw AES key bytes; empty means the object is stored in the clear, which is not an
            // error - it is what an unencrypted bucket, and every object written before encryption
            // was enabled, looks like.
            std::string material;

            // Non-empty if the key was named but cannot be used, in which case material is empty
            // and the caller must refuse rather than fall back to storing anything in the clear.
            std::string error;
        };

        // Key material a write into this bucket has to use. A bucket that names a key that has
        // been revoked, scheduled for deletion or removed outright fails the write. The alternative
        // - storing the object unencrypted because the key was unavailable - would leave a bucket
        // whose objects are encrypted apart from the ones written while nobody was looking, which
        // is the failure mode encryption at rest exists to rule out.
        KeyLookup writeKeyForBucket(const Database::Entity::ESM::Bucket &bucket) {

            if (bucket.encryptionKeyErn.empty()) return {};

            const auto key = Database::RepositoryFactory::instance().ekmRepository()->findKeyByErn(bucket.encryptionKeyErn);
            if (!key.has_value()) {
                return {.error = "Bucket is encrypted under a key that no longer exists, keyErn: " + bucket.encryptionKeyErn};
            }
            if (key->keyMaterial.empty()) {
                return {.error = "Bucket is encrypted under a key that has no key material, keyErn: " + bucket.encryptionKeyErn};
            }
            if (key->status != Database::Entity::EKM::KeyStatus::AVAILABLE) {
                return {
                    .error = "Bucket is encrypted under a key that is " + Database::Entity::EKM::KeyStatusToString(key->status) +
                             " and can no longer encrypt, keyErn: " + bucket.encryptionKeyErn +
                             " - point the bucket at another key with \"esm enable-encryption\""
                };
            }
            return {.material = Core::CryptoUtils::Base64Decode(key->keyMaterial)};
        }

        // Key material needed to read an object back, by the key ERN the object recorded.
        //
        // Unlike the write side this does not look at the key's status: EKM blocks a revoked or
        // pending-deletion key from encrypting anything new but never from decrypting, precisely so
        // that data already written under it stays recoverable while it is migrated off.
        KeyLookup readKeyForObject(const std::string &keyErn) {

            if (keyErn.empty()) return {};

            const auto key = Database::RepositoryFactory::instance().ekmRepository()->findKeyByErn(keyErn);
            if (!key.has_value()) {
                return {.error = "Object is encrypted under a key that no longer exists, keyErn: " + keyErn};
            }
            if (key->keyMaterial.empty()) {
                return {.error = "Object is encrypted under a key that has no key material, keyErn: " + keyErn};
            }
            return {.material = Core::CryptoUtils::Base64Decode(key->keyMaterial)};
        }

    } // namespace

    // Attributes travel as a header on put-object, because the body is the object's bytes and has
    // no room for anything else. The JSON is the same shape set-object-attributes takes, so a
    // client has one representation of an attribute map to produce rather than two.
    static std::optional<std::map<std::string, Database::Entity::COM::Variant> > attributesFromHeader(const request<string_body> &req,
                                                                                                      const char *headerName = "x-euclid-attributes") {

        const auto header = std::string(req[headerName]);
        if (header.empty()) return std::map<std::string, Database::Entity::COM::Variant>{};

        try {
            const auto parsed = boost::json::parse(header);
            if (!parsed.is_object()) return std::nullopt;

            std::map<std::string, Database::Entity::COM::Variant> attributes;
            for (const auto &element: parsed.as_object()) {
                attributes[std::string(element.key())] = Dto::ESM::EsmMapper::toEntity(boost::json::value_to<Dto::COM::Variant>(element.value()));
            }
            return attributes;

        } catch (const std::exception &e) {
            log_warning << "ESM could not read the " << headerName << " header, error: " << e.what();
            return std::nullopt;
        }
    }

    // ── Object events ────────────────────────────────────────────────────────
    // The three events that say what happened to an object, published from every path that changes
    // one: an upload, a multipart completion, a copy, a move, an attribute change, a delete, a
    // purge. Clients subscribe to these through EES, which is why they are emitted through one
    // function rather than written out at each call site - a listener that never hears about the
    // objects a purge removed holds a view of the bucket that is quietly wrong, and the way to
    // keep that from happening is for there to be a single place that says what an object event
    // is and a single list of the places that have to send one.
    //
    // The payload is flat, and its values are strings, numbers and booleans, because a
    // subscription filter matches a payload field by equality (EventBus::Publish). That is what
    // makes "every object in this bucket", "everything under this prefix" and "no directory
    // markers" expressible without a subscriber receiving everything and discarding most of it.
    // "accountId" is the field that decides an event is never stored for another account at all,
    // so it is always present.
    constexpr auto kObjectCreated = "esm.object.created";
    constexpr auto kObjectUpdated = "esm.object.updated";
    constexpr auto kObjectDeleted = "esm.object.deleted";

    // userId is who asked for the change, which is not always the object's owner - a move made by
    // an operator does not change who uploaded the thing being moved, and a listener usually wants
    // to know both.
    static void notifyBucketSubscriptions(const std::string &eventType, const std::string &bucketErn, const std::string &key,
                                          const std::string &ern, long size, const std::string &contentType,
                                          const std::string &md5Sum, const std::string &versionId, bool directory,
                                          const boost::json::object &attributes,
                                          const boost::json::object &systemAttributes,
                                          const std::string &bucketPriority,
                                          const std::vector<Database::Entity::ESM::Subscription> *resolved,
                                          const std::string &heldBy);

    // Records that an object was used, if that is worth a write - see Object::lastAccessed and
    // AccessWorthRecording(). Never fails the request it is part of: an access that could not be
    // written costs a lifecycle rule an hour of accuracy, and refusing a read over it would be absurd.
    static void noteAccess(const Database::Entity::ESM::Object &object) {
        const auto granularity = std::chrono::seconds(
            std::max<long>(0, Core::Configuration::instance().getOr<long>("euclid.modules.esm.last-access-granularity", 3600)));
        const auto now = std::chrono::system_clock::now();
        if (!Database::Entity::ESM::AccessWorthRecording(object, now, granularity)) return;
        if (!Database::RepositoryFactory::instance().esmRepository()->recordObjectAccess(object.ern, now)) {
            log_debug << "ESM could not record an object access, ern: " << object.ern;
        }
    }

    // ── Lifecycle ────────────────────────────────────────────────────────────

    static std::filesystem::path esmDataDir() {
        return Core::Configuration::instance().getOr<std::string>("euclid.modules.esm.data-dir", kDefaultDataDir);
    }

    static std::filesystem::path esmArchiveDir() {
        return Core::Configuration::instance().getOr<std::string>("euclid.modules.esm.archive-dir", kDefaultArchiveDir);
    }

    // The directory an object's file lives under: the storage directory it was written to, or the
    // data directory for one written before there was a choice - see StorageDirs.h.
    static std::filesystem::path objectRoot(const Database::Entity::ESM::Object &object) {
        return ObjectRoot(object.internalDir, esmDataDir());
    }

    // Removes an object's file from its storage directory. An archived object has none there; its
    // member in the month's zip is simply no longer referenced, and goes with the zip - see
    // reclaimArchives().
    static void removeObjectFile(const Database::Entity::ESM::Object &object) {
        if (object.internalName.empty()) return;
        std::error_code ec;
        Core::DirUtils::RemoveFile(objectRoot(object), object.internalName, ec);
        if (ec)
            log_warning << "Could not remove object file, internalName: " << object.internalName << ", internalDir: " << object.internalDir
                    << ", error: " << ec.message();
    }

    // Deletes the oldest non-current versions of a key beyond its bucket's maxVersions, file and
    // row. Called once a new version has been kept, which is the only time a key gains one, so a
    // key is never over the limit for longer than that upload takes. A version that cannot be
    // deleted is logged and left for the next upload to try again.
    static void pruneVersions(const std::optional<Database::Entity::ESM::Bucket> &bucket, const std::string &ern) {
        if (!bucket.has_value() || bucket->maxVersions <= 0) return;
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        for (const auto &version: Database::Entity::ESM::VersionsBeyondLimit(repo->listObjectVersions(ern), bucket->maxVersions)) {
            if (!repo->deleteObjectVersion(ern, version.versionId)) {
                log_warning << "ESM could not prune object version, ern: " << ern << ", versionId: " << version.versionId;
                continue;
            }
            // The row first: a file left behind is disk nothing accounts for, a row left without
            // its file is a version that answers 500 when somebody reads it.
            removeObjectFile(version);
            log_info << "ESM object version pruned, ern: " << ern << ", versionId: " << version.versionId << ", maxVersions: " << bucket->maxVersions;
        }
    }

    // The answer to reading an archived object: not gone, but not here either.
    static std::optional<response<string_body> > refuseArchived(const request<string_body> &req, const Database::Entity::ESM::Object &object) {
        if (object.lifecycleState != Database::Entity::ESM::LifecycleState::ARCHIVED) return std::nullopt;
        return EsmServer::ErrorResponse(req, status::conflict,
                                        "Object is archived, key: " + object.key + "; restore it first with restore-object");
    }

    // The zip an object archived now goes into, relative to the archive directory: one per bucket
    // and month, "archive-<bucket>-<MMYYYY>.zip", under the bucket's account and namespace -
    // bucket names are only unique within those. The month is the month it was archived in (UTC).
    static std::string archiveFileFor(const Database::Entity::ESM::Bucket &bucket, const std::chrono::system_clock::time_point when) {
        const std::chrono::year_month_day day{std::chrono::floor<std::chrono::days>(when)};
        std::ostringstream name;
        name << "archive-" << bucket.name << "-" << std::setw(2) << std::setfill('0') << static_cast<unsigned>(day.month())
                << std::setw(4) << static_cast<int>(day.year()) << ".zip";
        return (std::filesystem::path(bucket.accountId) / (bucket.nameSpace.empty() ? "default" : bucket.nameSpace) / name.str()).generic_string();
    }

    // Whether deflating the bytes is worth it: not for ciphertext, and not for formats that are
    // compressed already, which only get slower to archive and restore.
    static bool worthDeflating(const Database::Entity::ESM::Object &object) {
        if (!object.encryptionKeyErn.empty()) return false;
        const auto &type = object.contentType;
        if (type.starts_with("image/") && type != "image/svg+xml" && type != "image/bmp" && type != "image/tiff") return false;
        if (type.starts_with("video/") || type.starts_with("audio/")) return false;
        for (const auto *packed: {
                 "application/zip", "application/gzip", "application/x-gzip", "application/x-bzip2", "application/x-xz",
                 "application/x-7z-compressed", "application/zstd", "application/pdf"
             }) {
            if (type == packed) return false;
        }
        return true;
    }

    // Archives one object: its file is appended to the month's zip for its bucket, the object is
    // marked ARCHIVED with where in the zip it went, and only then is the file removed.
    //
    // The mark is conditional on the object being as it was read - still STANDARD, still the same
    // file - so a re-upload, delete, move or concurrent archive in between wins. What this
    // appended is then a member nothing refers to, which costs space and nothing else. Until the
    // mark, the object reads as it always did from its own file.
    static bool archiveObject(const Database::Entity::ESM::Object &object, const Database::Entity::ESM::Bucket &bucket, std::string &error) {

        const auto source = Core::DirUtils::FindFilePath(objectRoot(object), object.internalName);
        std::error_code ec;
        if (!std::filesystem::exists(source, ec)) {
            error = "the object's file is not on disk";
            return false;
        }

        const auto now = std::chrono::system_clock::now();
        auto archived = object;
        archived.archiveFile = archiveFileFor(bucket, now);
        // A key is a path already; a zip member's name may not start with one.
        auto entryName = object.key;
        while (entryName.starts_with('/')) entryName.erase(0, 1);
        if (entryName.empty()) entryName = object.internalName;
        try {
            archived.archiveMember = Core::ArchiveZip::Append(esmArchiveDir() / archived.archiveFile, entryName, source, worthDeflating(object));
        } catch (const std::exception &ex) {
            error = std::string("could not append to the archive: ") + ex.what();
            return false;
        }
        // The zip, before the object is marked ARCHIVED and its own file removed below: from then
        // on the member is the only copy.
        if (!persistObjectFile(esmArchiveDir() / archived.archiveFile, "archive, key: " + object.key)) {
            error = "could not sync the archive to disk";
            return false;
        }

        archived.lifecycleState = Database::Entity::ESM::LifecycleState::ARCHIVED;
        archived.archivedAt = now;
        archived.restoredAt.reset();
        archived.restoredUntil.reset();
        if (!Database::RepositoryFactory::instance().esmRepository()->setObjectLifecycle(archived, Database::Entity::ESM::LifecycleState::STANDARD)) {
            error = "object changed or is already archived";
            return false;
        }
        removeObjectFile(object);
        log_info << "ESM object archived, bucket: " << object.bucketErn << ", key: " << object.key << ", archive: " << archived.archiveFile
                << ", offset: " << archived.archiveMember.offset << ", size: " << archived.archiveMember.size
                << ", stored: " << archived.archiveMember.compressedSize;
        return true;
    }

    // Days a restore keeps an object online: what the caller asked for, else the grace period of
    // the rule that covers it, else euclid.modules.esm.restore-days.
    static long restoreDaysFor(const Database::Entity::ESM::Object &object, const std::optional<Database::Entity::ESM::Bucket> &bucket, const long requested) {
        if (requested > 0) return requested;
        if (bucket.has_value()) {
            if (const auto *rule = Database::Entity::ESM::RuleFor(bucket->lifecycleRules, object.key)) return rule->restoreDays;
        }
        return std::max<long>(1, Core::Configuration::instance().getOr<long>("euclid.modules.esm.restore-days", 7));
    }

    // Restores one archived object: its member is extracted back to where the object's file
    // belongs - checked against its size and CRC on the way - and then the object is marked
    // STANDARD with the grace period that decides when the sweep may take it back. The member
    // stays in the zip, unreferenced.
    static bool restoreObject(const Database::Entity::ESM::Object &object, const long days, std::string &error) {

        // Back where it came from: the row still names that directory, and changing it here would
        // take a write of its own that setObjectLifecycle() does not make.
        const auto dataDir = objectRoot(object);
        if (object.archiveFile.empty()) {
            error = "the object is marked archived but names no archive";
            return false;
        }
        try {
            Core::ArchiveZip::Extract(esmArchiveDir() / object.archiveFile, object.archiveMember,
                                      Core::DirUtils::CreateFilePath(dataDir, object.internalName));
        } catch (const std::exception &ex) {
            error = std::string("could not extract it from the archive: ") + ex.what();
            return false;
        }
        if (!persistObjectFile(Core::DirUtils::FindFilePath(dataDir, object.internalName), "restore, key: " + object.key)) {
            error = "could not sync the restored file to disk";
            return false;
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto now = std::chrono::system_clock::now();
        auto restored = object;
        restored.lifecycleState = Database::Entity::ESM::LifecycleState::STANDARD;
        restored.archivedAt.reset();
        restored.archiveFile.clear();
        restored.archiveMember = {};
        restored.restoredAt = now;
        restored.restoredUntil = now + std::chrono::days(days);
        if (!repo->setObjectLifecycle(restored, Database::Entity::ESM::LifecycleState::ARCHIVED)) {
            // Restored by somebody else, whose file this is too; or deleted or replaced, in which
            // case what was just extracted belongs to nothing.
            if (const auto current = repo->findObjectByErn(object.ern); !current || current->internalName != object.internalName) {
                removeObjectFile(object);
            }
            error = "object changed while it was being restored";
            return false;
        }
        log_info << "ESM object restored, bucket: " << object.bucketErn << ", key: " << object.key << ", days: " << days;
        return true;
    }

    // Deletes the zips no object is archived in any more - every member restored, deleted or
    // overwritten. Left alone for a day after their last append: between an append and the
    // object being marked ARCHIVED, a zip has a member nothing refers to yet.
    static long reclaimArchives() {
        const auto root = esmArchiveDir();
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto settled = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);

        std::vector<std::filesystem::path> zips;
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec) && it->path().extension() == ".zip") zips.push_back(it->path());
        }

        long removed = 0;
        for (const auto &zip: zips) {
            if (const auto written = std::filesystem::last_write_time(zip, ec); ec || written > settled) continue;
            const auto relative = std::filesystem::relative(zip, root, ec).generic_string();
            if (ec || repo->archiveInUse(relative)) continue;
            if (Core::ArchiveZip::Remove(zip)) {
                ++removed;
                log_info << "ESM archive removed, nothing left in it: " << relative;
            }
        }
        return removed;
    }

    static boost::json::object lifecycleRuleToJson(const Database::Entity::ESM::LifecycleRule &rule) {
        return {
            {"id", rule.id},
            {"prefix", rule.prefix},
            {"archiveAfterDays", static_cast<std::int64_t>(rule.archiveAfterDays)},
            {"restoreDays", static_cast<std::int64_t>(rule.restoreDays)},
            {"enabled", rule.enabled}
        };
    }

    static boost::json::object lifecycleOfObject(const Database::Entity::ESM::Object &object) {
        boost::json::object out{
            {"ern", object.ern},
            {"bucketErn", object.bucketErn},
            {"key", object.key},
            {"lifecycleState", Database::Entity::ESM::LifecycleStateToString(object.lifecycleState)}
        };
        if (object.archivedAt) out["archivedAt"] = Core::DateTimeUtils::ToISO8601(*object.archivedAt);
        if (object.restoredAt) out["restoredAt"] = Core::DateTimeUtils::ToISO8601(*object.restoredAt);
        if (object.restoredUntil) out["restoredUntil"] = Core::DateTimeUtils::ToISO8601(*object.restoredUntil);
        if (!object.archiveFile.empty()) out["archiveFile"] = object.archiveFile;
        return out;
    }

    // Set when the server is going away, so a sweep in the middle of a bucket stops at the next
    // object instead of holding the shutdown for the rest of its time budget.
    static std::atomic<bool> s_lifecycleStopping{false};

    // One run of the lifecycle sweep: walks the buckets that have rules, in key order, archiving
    // what a rule says should be, for up to euclid.modules.esm.lifecycle-sweep-budget seconds.
    // Where it stopped is stored, so the next run - in this instance or another - carries on from
    // there instead of starting over; a pass that reaches the end of the last bucket clears it.
    //
    // @return objects archived.
    long EsmServer::SweepLifecycle(const std::chrono::seconds budget) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto pageSize = std::max<long>(1, Core::Configuration::instance().getOr<long>("euclid.modules.esm.lifecycle-page-size", 1000));
        const auto deadline = std::chrono::steady_clock::now() + budget;

        const auto buckets = repo->listBucketsWithLifecycleRules();
        if (buckets.empty()) {
            repo->setLifecycleCursor("", "");
            // Rules removed do not empty the archive; restores and deletes still can.
            reclaimArchives();
            return 0;
        }

        const auto cursor = repo->lifecycleCursor();
        auto bucketIt = buckets.begin();
        std::string afterKey;
        if (cursor.has_value()) {
            bucketIt = std::lower_bound(buckets.begin(), buckets.end(), cursor->first,
                                        [](const auto &bucket, const std::string &ern) { return bucket.ern < ern; });
            // The bucket it stopped in, where it stopped; one that has gone since, from the start
            // of the next.
            if (bucketIt != buckets.end() && bucketIt->ern == cursor->first) afterKey = cursor->second;
        }

        long archived = 0, examined = 0;
        for (; bucketIt != buckets.end(); ++bucketIt, afterKey.clear()) {
            while (true) {
                if (s_lifecycleStopping.load() || std::chrono::steady_clock::now() >= deadline) {
                    repo->setLifecycleCursor(bucketIt->ern, afterKey);
                    log_info << "ESM lifecycle sweep paused, examined: " << examined << ", archived: " << archived << ", at bucket: " << bucketIt->ern;
                    return archived;
                }
                const auto objects = repo->listObjectsAfter(bucketIt->ern, afterKey, pageSize);
                if (objects.empty()) break;

                const auto now = std::chrono::system_clock::now();
                for (const auto &object: objects) {
                    ++examined;
                    const auto *rule = Database::Entity::ESM::RuleFor(bucketIt->lifecycleRules, object.key);
                    if (rule == nullptr) continue;

                    const Database::Entity::ESM::LifecycleFacts facts{
                        .state = object.lifecycleState,
                        .archivable = Database::Entity::ESM::IsDownloadable(object.status) && !Database::Entity::ESM::IsDirectoryKey(object.key),
                        .lastUsed = Database::Entity::ESM::LastUsed(object),
                        .lastAccessed = object.lastAccessed,
                        .restoredAt = object.restoredAt,
                        .restoredUntil = object.restoredUntil
                    };
                    if (!Database::Entity::ESM::ShouldArchive(facts, *rule, now)) continue;

                    if (std::string error; archiveObject(object, *bucketIt, error)) {
                        ++archived;
                    } else {
                        log_warning << "ESM lifecycle sweep could not archive, key: " << object.key << ", error: " << error;
                    }
                }
                afterKey = objects.back().key;
                repo->setLifecycleCursor(bucketIt->ern, afterKey);
                if (static_cast<long>(objects.size()) < pageSize) break;
            }
        }

        repo->setLifecycleCursor("", "");
        const auto reclaimed = reclaimArchives();
        log_info << "ESM lifecycle sweep finished a pass, buckets: " << buckets.size() << ", examined: " << examined << ", archived: " << archived
                << ", archives removed: " << reclaimed;
        return archived;
    }

    // What holds a bucket's events back: its own ERN while it is stopped, nothing otherwise.
    static std::string heldByOf(const std::optional<Database::Entity::ESM::Bucket> &bucket) {
        return bucket.has_value() && bucket->stopped ? bucket->ern : std::string{};
    }

    // @param resolved the bucket's subscriptions, already looked up, or null to look them up here.
    // A bucket's subscriptions do not change while a page of it is being removed, so a purge
    // resolves them once and hands them down - it used to be a query per object, which on a
    // million-object bucket is a million round trips for an answer that was the same every time.
    static void publishObjectEvent(const std::string &eventType, const Database::Entity::ESM::Object &object,
                                   const std::optional<Database::Entity::ESM::Bucket> &bucket, const std::string &userId,
                                   const std::vector<Database::Entity::ESM::Subscription> *resolved = nullptr) {

        // A key is a path by convention only. A subscriber watching one "directory" has to be able
        // to name it, so that convention is spelled out once, here, instead of by each of them.
        const auto slash = object.key.rfind('/');
        const auto prefix = slash == std::string::npos ? std::string() : object.key.substr(0, slash + 1);

        // Falls back to the bucket's account for objects written before ESM recorded one per
        // object: an event with no accountId reaches every subscriber of every account, which is
        // the one failure here that would not be visible as a missing event.
        const auto accountId = !object.accountId.empty()
                                   ? object.accountId
                                   : bucket.has_value()
                                         ? bucket->accountId
                                         : std::string();

        // Bucket subscriptions are fed from here for the same reason: this is the one place that
        // sees every object event. Before, only the three paths that create an object notified
        // them, so a subscriber never heard about a delete - which the event service did report,
        // and which anything replacing it has to.
        // Converted here rather than in the fan-out, so an object with many subscriptions pays for
        // it once. Binary values are left out: a notification is metadata, and nothing that reads
        // one wants a blob inlined into it.
        // Serialised as Variant DTOs - {"type":..,"value":..} - and not as bare scalars, because
        // that is the shape the far end parses: EqsServer reads these back with
        // value_to<Dto::COM::Variant>, and ENS already sends its own attributes this way. A bare
        // scalar is accepted by nothing and throws where it is read, two modules away from here.
        const auto asJson = [](const std::map<std::string, Database::Entity::COM::Variant> &source) {
            boost::json::object out;
            for (const auto &[name, variant]: source) {
                out[name] = boost::json::value_from(Dto::ESM::EsmMapper::toDto(variant));
            }
            return out;
        };

        // A stopped bucket's events are made and kept, and not delivered - see Bucket::stopped. The
        // bucket's ERN is what holds them, so starting it again finds every one.
        const auto heldBy = heldByOf(bucket);

        notifyBucketSubscriptions(eventType, object.bucketErn, object.key, object.ern, object.size,
                                  object.contentType, object.md5Sum, object.versionId,
                                  Database::Entity::ESM::IsDirectoryKey(object.key),
                                  asJson(object.attributes), asJson(object.systemAttributes),
                                  bucket.has_value() ? bucket->priority : std::string{}, resolved, heldBy);

        boost::json::object event{
            {"ern", object.ern},
            {"bucketErn", object.bucketErn},
            {"bucketName", bucket.has_value() ? bucket->name : std::string()},
            {"key", object.key},
            {"prefix", prefix},
            {"directory", Database::Entity::ESM::IsDirectoryKey(object.key)},
            {"size", object.size},
            {"contentType", object.contentType},
            {"md5Sum", object.md5Sum},
            {"owner", object.owner},
            {"userId", userId},
            {"accountId", accountId},
            {"region", object.region},
            {"namespace", object.nameSpace},
            {"eventTime", Core::DateTimeUtils::ToISO8601(std::chrono::system_clock::now())}
        };
        // Which version the event is about, in a versioned bucket - without it a listener cannot
        // fetch the version the event describes once a later write has replaced it. Omitted where
        // there is none, so an unversioned bucket's events look exactly as they did before.
        if (!object.versionId.empty()) event["versionId"] = object.versionId;

        Database::EventBus::instance().Publish(eventType, event, "esm", Database::EventBus::Delivery{.heldBy = heldBy});
    }

    // The same events publishObjectEvent() writes, for a whole page at once.
    //
    // Identical envelopes, identical order, identical subscriber rules - what changes is that the
    // bucket's subscriptions and the bus's subscriber list are each resolved once for the page
    // instead of once per object, and the envelopes reach the store in one insert rather than one
    // apiece. On a loaded installation an insert is a round trip of about 13.6 ms, so a page of
    // 1,000 spent roughly 13.6 s telling people about a deletion that took 19 ms to do.
    //
    // Still one event per object. A subscriber keeping an index of keys has to learn which ones
    // went, and nothing about batching the writes changes what is written.
    static void publishObjectEventsBatched(const std::string &eventType,
                                           const std::vector<Database::Entity::ESM::Object> &objects,
                                           const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                           const std::string &userId) {

        if (objects.empty()) return;

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto subscriptions = repo->listSubscriptionsBySourceErnCached(objects.front().bucketErn);
        const auto heldBy = heldByOf(bucket);

        const auto asJson = [](const std::map<std::string, Database::Entity::COM::Variant> &source) {
            boost::json::object out;
            for (const auto &[name, variant]: source) {
                out[name] = boost::json::value_from(Dto::ESM::EsmMapper::toDto(variant));
            }
            return out;
        };

        std::vector<std::pair<boost::json::value, Database::EventBus::Delivery> > deliveries;
        std::vector<std::pair<boost::json::value, Database::EventBus::Delivery> > publications;
        std::vector<std::pair<boost::json::value, Database::EventBus::Delivery> > events;
        events.reserve(objects.size());

        for (const auto &object: objects) {

            const auto directory = Database::Entity::ESM::IsDirectoryKey(object.key);
            const auto attributes = asJson(object.attributes);
            const auto systemAttributes = asJson(object.systemAttributes);

            const auto slash = object.key.rfind('/');
            const auto prefix = slash == std::string::npos ? std::string() : object.key.substr(0, slash + 1);

            const auto accountId = !object.accountId.empty()
                                       ? object.accountId
                                       : bucket.has_value()
                                             ? bucket->accountId
                                             : std::string();

            // ── the bucket's own subscriptions ──────────────────────────────
            if (!subscriptions.empty()) {
                boost::json::object notification = {
                    {"eventType", eventType},
                    {"bucketErn", object.bucketErn},
                    {"key", object.key},
                    {"ern", object.ern},
                    {"size", object.size},
                    {"contentType", object.contentType},
                    {"md5Sum", object.md5Sum},
                    {"attributes", attributes},
                    {"systemAttributes", systemAttributes},
                };
                if (!object.versionId.empty()) notification["versionId"] = object.versionId;
                const auto body = boost::json::serialize(notification);

                for (const auto &subscription: subscriptions) {
                    if (!subscription.eventTypes.empty()
                        && std::ranges::find(subscription.eventTypes, eventType) == subscription.eventTypes.end()) {
                        continue;
                    }
                    if (!subscription.prefix.empty() && !object.key.starts_with(subscription.prefix)) continue;
                    if (directory && !subscription.directories) continue;

                    const Database::EventBus::Delivery delivery{
                        .targetErn = subscription.targetErn,
                        .sourceErn = object.bucketErn,
                        .messageId = Core::UuidUtils::CreateRandomUuid(),
                        .heldBy = heldBy
                    };
                    // See the single-object path above for why this is the bucket's own figure
                    // rather than a resolved one.
                    boost::json::object payloadObject{
                        {"body", body},
                        {"attributes", attributes},
                        {"systemAttributes", systemAttributes}
                    };
                    if (bucket.has_value() && !bucket->priority.empty()) {
                        payloadObject["bucketPriority"] = bucket->priority;
                    }
                    const boost::json::value payload = payloadObject;

                    if (subscription.type == "SQS") deliveries.emplace_back(payload, delivery);
                    else if (subscription.type == "SNS") publications.emplace_back(payload, delivery);
                }
            }

            // ── the event bus ───────────────────────────────────────────────
            boost::json::object event{
                {"ern", object.ern},
                {"bucketErn", object.bucketErn},
                {"bucketName", bucket.has_value() ? bucket->name : std::string()},
                {"key", object.key},
                {"prefix", prefix},
                {"directory", directory},
                {"size", object.size},
                {"contentType", object.contentType},
                {"md5Sum", object.md5Sum},
                {"owner", object.owner},
                {"userId", userId},
                {"accountId", accountId},
                {"region", object.region},
                {"namespace", object.nameSpace},
                {"eventTime", Core::DateTimeUtils::ToISO8601(std::chrono::system_clock::now())}
            };
            if (!object.versionId.empty()) event["versionId"] = object.versionId;
            events.emplace_back(std::move(event), Database::EventBus::Delivery{.heldBy = heldBy});
        }

        auto &bus = Database::EventBus::instance();
        bus.PublishBatch("esm.subscription.delivery", deliveries, "esm");
        bus.PublishBatch("esm.subscription.publication", publications, "esm");
        bus.PublishBatch(eventType, events, "esm");
    }

    // Database::ParseMatch() for the actions that change many objects at once - delete-objects,
    // purge-bucket and touch-object - with one rule more.
    //
    // An empty text is no filter to ParseMatch(), and for a listing that is right: everything. For
    // these it is too, as long as nobody asked for a pattern - no prefix has always meant the whole
    // bucket. But a match type with no text is a pattern that went missing on the way, an unset
    // shell variable say, and answering it with the whole bucket would delete or re-announce what
    // nobody named. Refused instead.
    static std::optional<std::string> ParseBulkMatch(const std::string &text, const std::string &name, Database::MatchType &type) {
        if (auto error = Database::ParseMatch(text, name, type)) return error;
        if (type != Database::MatchType::Prefix && text.empty()) {
            return "matchType '" + name + "' needs a non-empty prefix to match; leave matchType out to mean the whole bucket";
        }
        return std::nullopt;
    }

    // What removeBucketObjects() actually removed, so a caller that keeps the bucket can adjust
    // its counters by that rather than zeroing them - a prefix-scoped purge leaves everything
    // outside the prefix in place, and those objects still have to be reflected.
    struct RemovedObjects {
        long size = 0;
        long count = 0;
        // Directory markers, kept apart for the same reason the bucket keeps them apart: they are
        // not objects, and a removal has to take each key out of whichever counter it went into.
        long directories = 0;
    };

    // Removes every object of a bucket under a prefix: its file, its row, and one delete event
    // each. Shared by purge-bucket and delete-bucket so the two cannot drift - a bucket's objects
    // outlive it otherwise, as rows nothing can reach and files nothing accounts for.
    //
    // Directories are included, unlike most listings here: leaving them would empty a bucket that
    // still could not be deleted. They are not counted, though, since they were never counted when
    // they were created.
    static RemovedObjects removeObjects(const std::vector<Database::Entity::ESM::Object> &objects,
                                        const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                        const std::string &userId, bool notify = true);

    // One pass over what the bucket holds right now, for the callers that answer inside the
    // request. Two things follow from that and are deliberate: the whole list is built before
    // anything is removed, and anything written while the pass runs is not in it. Both are
    // acceptable for a bucket small enough to empty inside a request, and are exactly why
    // --async exists for one that is not - see removeBucketObjectsPaged().
    static RemovedObjects removeBucketObjects(const std::string &bucketErn, const std::string &prefix,
                                              const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                              const std::string &userId, const bool notify = true,
                                              const Database::MatchType matchType = Database::MatchType::Prefix) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto objects = repo->listObjects(bucketErn, prefix, -1, -1, "", "asc", true, matchType);
        return removeObjects(objects, bucket, userId, notify);
    }

    // How many objects one pass of the background removal holds in memory at a time.
    //
    // The whole bucket used to be listed in one call, which meant a million-object bucket built a
    // million entities before deleting any of them - the allocation that ends the process, and
    // with it the removal.
    long PurgePageSize() {
        constexpr long kDefaultPurgePageSize = 1000;
        return std::max<long>(1, Core::Configuration::instance().getOr<long>("euclid.modules.esm.purge-page-size", kDefaultPurgePageSize));
    }

    // One page of a bucket's objects removed, repeatedly, until there are none left to find.
    //
    // Always asks for page *zero*. The objects are gone by the time the next page is asked for, so
    // what was page one is now page zero - paging forward with an index would step over exactly as
    // many objects as it removed and leave half the bucket behind.
    //
    // Looping rather than taking one snapshot is the other half of this. A single pass removes
    // what existed when it started and nothing else, so a bucket still being written to - a
    // transfer server delivering into it, say - is never emptied however long the pass runs, and
    // the removal reports success with the bucket not empty. Looping means the work finishes when
    // the bucket is empty rather than when the list taken at the start is exhausted.
    //
    // @param onProgress called after each page with what that page removed, so a caller can move
    // the bucket's counters as the work happens instead of once at the end.
    // @param shouldStop asked after each page; true ends the loop. This is how a worker that has
    // lost its claim gets out rather than carrying on removing objects another worker is also
    // removing and counting.
    static RemovedObjects removeBucketObjectsPaged(const std::string &bucketErn, const std::string &prefix,
                                                   const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                                   const std::string &userId,
                                                   const std::function<void(const RemovedObjects &)> &onProgress,
                                                   const std::function<bool()> &shouldStop = [] { return false; },
                                                   const bool notify = true,
                                                   const Database::MatchType matchType = Database::MatchType::Prefix) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto pageSize = PurgePageSize();

        RemovedObjects total;
        while (true) {
            // Page zero every time works for a pattern as it does for a prefix: whatever matched
            // and was removed no longer matches, because it is no longer there.
            const auto objects = repo->listObjects(bucketErn, prefix, pageSize, 0, "", "asc", true, matchType);
            if (objects.empty()) break;

            const auto removed = removeObjects(objects, bucket, userId, notify);
            total.size += removed.size;
            total.count += removed.count;
            total.directories += removed.directories;
            onProgress(removed);
            if (shouldStop()) break;

            // A page that came back full and removed nothing would otherwise be asked for again
            // for ever. It means something is refusing to delete - a permission, a broken row -
            // and the honest thing is to stop and say so rather than spin.
            if (removed.size == 0 && removed.count == 0) {
                log_warning << "ESM background removal made no progress on a page of " << objects.size()
                        << ", stopping, ern: " << bucketErn << ", prefix: " << prefix;
                break;
            }
        }
        return total;
    }

    // The removal itself, given the objects to remove. Split out so that deleting a bucket's worth
    // of objects and deleting a handful named by key are the same operation - a file, a row and a
    // delete event each - rather than two loops that agree today and drift tomorrow.
    static RemovedObjects removeObjects(const std::vector<Database::Entity::ESM::Object> &objects,
                                        const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                        const std::string &userId, const bool notify) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        RemovedObjects removed;
        if (objects.empty()) return removed;

        // The files first, one syscall each and no round trip anywhere - measured at 78,783 a
        // second on this installation, against about 73 a second for anything that has to reach
        // the database. Whatever this loop is slow at, it is not the files.
        std::vector<std::string> erns;
        erns.reserve(objects.size());
        for (const auto &object: objects) {
            removeObjectFile(object);
            erns.push_back(object.ern);

            removed.size += object.size;
            // Split the same way put-object adds them, so a purge that clears a transfer bucket's
            // scaffolding takes the directory counter down with it instead of leaving it standing.
            if (Database::Entity::ESM::IsDirectoryKey(object.key)) {
                removed.directories++;
            } else {
                removed.count++;
            }
        }

        // Their non-current versions with them, a page at a time like the objects: one query to
        // find them - which finds nothing in a bucket that never had versioning - and one to
        // delete them. Not counted: the bucket's counters describe its current objects only.
        for (const auto &version: repo->listObjectVersionsByErns(erns)) removeObjectFile(version);
        repo->deleteObjectVersionsByErns(erns);

        // The rows in one statement rather than one apiece. Measured on this installation under
        // load: 1,000 rows took 13,714 ms one at a time and 19 ms together.
        repo->deleteObjectsByErns(erns);

        // Still one event per object - a bulk delete is the cheapest way to make a listener's view
        // of a bucket wrong, and "the bucket is gone" would not tell it which of the objects it
        // was tracking went with it. What changed is that the bucket's subscriptions are resolved
        // once for the whole page instead of once per object.
        //
        // Unless the caller asked for silence. A cleanup of test data has no audience for a
        // million delete notifications, and sending them anyway is not free at either end: the
        // last such purge fed a listener's queue at 1,600 a minute for hours and kept an
        // application pool scaled up for the duration. Off by request only - a subscriber keeping
        // an index of keys goes quietly stale otherwise.
        if (!notify) return removed;

        publishObjectEventsBatched(kObjectDeleted, objects, bucket, userId);
        return removed;
    }

    // Resolves keys to objects and removes them. A key that names nothing is skipped rather than
    // refused: a caller deleting a list it assembled earlier should not have the whole batch fail
    // because one object went in the meantime, and "it is not there" is the outcome they asked
    // for. The count says how many actually went, so a caller who cares can compare.
    static RemovedObjects removeObjectsByKey(const std::string &bucketErn, const std::vector<std::string> &keys,
                                             const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                             const std::string &userId) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        std::vector<Database::Entity::ESM::Object> objects;
        objects.reserve(keys.size());
        for (const auto &key: keys) {
            if (auto object = repo->findObjectByBucketAndKey(bucketErn, key)) {
                objects.push_back(*std::move(object));
            } else {
                log_debug << "ESM delete-objects: no object at key, bucket: " << bucketErn << ", key: " << key;
            }
        }
        return removeObjects(objects, bucket, userId);
    }

    // How long a claim survives without a page finishing before another instance may take the job.
    //
    // Long enough that a page of a slow bucket does not look like a death, short enough that an
    // instance the autoscaler stopped is picked up while somebody is still waiting for the answer.
    static long PurgeClaimStaleSeconds() {
        constexpr long kDefaultStaleSeconds = 60;
        return std::max<long>(5, Core::Configuration::instance().getOr<long>("euclid.modules.esm.purge-claim-stale-seconds", kDefaultStaleSeconds));
    }

    // Carries out one claimed job, and removes it when there is nothing left to do.
    //
    // Runs on a detached thread. That is still the right shape - a purge takes minutes and cannot
    // be answered inside a request - but it is no longer the only record that the work exists: the
    // job document is, which is what makes an instance being stopped a pause rather than an end.
    static void workPurgeJob(const Database::Entity::ESM::PurgeJob &job) {

        const auto work = Database::BackgroundWork::Begin("esm");
        std::thread([job, work] {
            const auto &worker = Database::InstanceName();
            try {
                log_info << "ESM background removal started, jobId: " << job.jobId << ", ern: " << job.bucketErn
                        << ", prefix: " << job.prefix << (job.matchType.empty() ? "" : ", matchType: " + job.matchType)
                        << (job.deleteBucket ? ", deleting the bucket afterwards" : "") << ", worker: " << worker;

                const auto repo = Database::RepositoryFactory::instance().esmRepository();

                // Checked when the job was asked for, so this fails only for a job written by a
                // euclid that knows a match type this one does not. Removing by a guess at what
                // it meant is the one thing not to do; the job stays for an instance that knows.
                const auto matchType = Database::ParseMatchType(job.matchType);
                if (!matchType.has_value()) {
                    log_error << "ESM background removal: unknown matchType, job left alone, jobId: " << job.jobId
                            << ", matchType: " << job.matchType;
                    return;
                }
                const auto bucket = repo->findBucketByErn(job.bucketErn);

                // A job for a bucket that is no longer there has nothing to do and nothing to
                // resume - somebody deleted it another way. Dropped rather than retried for ever.
                if (!bucket.has_value()) {
                    log_info << "ESM background removal: bucket is gone, dropping job, jobId: " << job.jobId << ", ern: " << job.bucketErn;
                    repo->deletePurgeJob(job.jobId);
                    return;
                }

                bool lostClaim = false;

                // Two things per page, and both matter. The bucket's counters move as the work
                // happens, so get-bucket-size shows progress - which is what the man page tells an
                // operator to watch. And the claim is refreshed, which is what tells another
                // instance's sweep that this job is being got on with rather than abandoned.
                const auto onProgress = [&](const RemovedObjects &page) {
                    if (!job.deleteBucket) repo->adjustBucketCounters(job.bucketErn, -page.size, -page.count, -page.directories);
                    if (!repo->heartbeatPurgeJob(job.jobId, worker, page.count, page.size)) lostClaim = true;
                };

                const auto removed = removeBucketObjectsPaged(job.bucketErn, job.prefix, bucket, job.userId, onProgress,
                                                              [&lostClaim] { return lostClaim; }, job.notify, *matchType);

                // Somebody else took this job while this worker was stalled. Stopping here rather
                // than finishing is the point: two workers removing and counting the same objects
                // is worse than one of them stopping early, and the one that holds the claim will
                // carry on.
                if (lostClaim) {
                    log_warning << "ESM background removal handed over, jobId: " << job.jobId << ", worker: " << worker << ", removed before handover: " << removed.count;
                    return;
                }

                if (job.deleteBucket) {
                    repo->deleteBucketByErn(job.bucketErn);
                    Database::EventBus::instance().Publish(
                        "esm.bucket.deleted",
                        boost::json::value{
                            {"ern", job.bucketErn},
                            {"name", bucket->name},
                            {"accountId", bucket->accountId},
                            {"region", bucket->region}
                        },
                        "esm");
                }

                // Last, so that a worker stopped at any point before this leaves a job for somebody
                // to find. The job is the only thing that says the work was ever asked for.
                repo->deletePurgeJob(job.jobId);
                log_info << "ESM background removal finished, jobId: " << job.jobId << ", ern: " << job.bucketErn << ", count: " << removed.count << ", size: " << removed.size;

            } catch (const std::exception &e) {
                // Nothing above this catch: an exception escaping a detached thread's entry
                // function calls std::terminate() and takes the whole module down. The job is left
                // where it is, claim and all, so the sweep picks it up once the claim goes stale.
                log_error << "ESM background removal failed, jobId: " << job.jobId << ", ern: " << job.bucketErn << ", error: " << e.what();
            }
        }).detach();
    }

    // Writes the request down, then starts working it.
    //
    // In that order, and the order is the whole point: between the two, the work exists as a
    // document that any instance can pick up. Before this, the only record was a thread, so an
    // instance stopped mid-purge - which the autoscaler does to anything it sees no requests on -
    // took the removal with it and left nothing to say it had been asked for.
    static std::string removeBucketObjectsInBackground(const std::string &bucketErn, const std::string &prefix,
                                                       const std::string &userId, const bool deleteBucket,
                                                       const bool notify = true, const std::string &matchType = {}) {

        Database::Entity::ESM::PurgeJob job;
        job.jobId = Core::UuidUtils::CreateRandomUuid();
        job.bucketErn = bucketErn;
        job.prefix = prefix;
        job.matchType = matchType;
        job.deleteBucket = deleteBucket;
        job.notify = notify;
        job.userId = userId;
        job.claimedBy = Database::InstanceName();
        job.claimedAt = std::chrono::system_clock::now();

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto stored = repo->upsertPurgeJob(job);

        workPurgeJob(stored);
        return stored.jobId;
    }

    // ── Bucket copies ────────────────────────────────────────────────────────

    // How many objects one page of a copy handles before the job's cursor and claim are refreshed.
    constexpr long kCopyPageSize = 500;

    // How long a finished copy job stays queryable through get-copy-job.
    constexpr auto kCopyJobRetention = std::chrono::hours(24 * 7);

    // Gives one object of the source its place in the target: a new row under the target's ERN,
    // and a file of its own name - a hard link to the source's file when both are on one file
    // system, a copy of it otherwise.
    //
    // A hard link is safe because ESM never changes an object file once written: an overwrite,
    // a multipart completion, a re-encryption and a restore all write a new file under a new
    // name. Two objects naming one inode therefore can never see each other's changes, and each
    // removes only its own name - the bytes go when the last name does. The bucket's encryption
    // key is the source's, so the bytes are valid in the target as they are.
    //
    // Returns how the object was placed, or nothing when it was skipped.
    enum class Placed { Linked, Copied, Marker };

    static std::optional<Placed> placeCopiedObject(const Database::Entity::ESM::Object &source, const Database::Entity::ESM::Bucket &target,
                                                   Database::Entity::ESM::Object &placed) {

        placed = source;
        placed.oid.clear();
        placed.bucketErn = target.ern;
        placed.ern = Core::createEsmObjectErn(target.accountId, target.nameSpace, target.name + "/" + source.key);
        // A copy is a new object with no history: its own version, if the target keeps versions.
        placed.versionId = target.versioning ? Database::Entity::ESM::NewVersionId() : std::string();
        placed.created = placed.modified = std::chrono::system_clock::now();
        placed.lastAccessed = placed.created;
        // A source restored from the archive for a while is, in the target, simply an object.
        placed.lifecycleState = Database::Entity::ESM::LifecycleState::STANDARD;
        placed.archivedAt.reset();
        placed.archiveFile.clear();
        placed.restoredAt.reset();
        placed.restoredUntil.reset();

        if (source.directory || source.internalName.empty()) return Placed::Marker;

        const auto sourcePath = Core::DirUtils::FindFilePath(objectRoot(source), source.internalName);
        std::error_code ec;
        if (!std::filesystem::exists(sourcePath, ec)) {
            log_warning << "ESM copy-bucket: object file missing, skipped, bucket: " << source.bucketErn << ", key: " << source.key;
            return std::nullopt;
        }

        const auto storageDir = NextStorageDir(esmDataDir(), static_cast<std::uintmax_t>(std::max<long>(0, source.size)));
        if (!storageDir.has_value()) throw std::runtime_error("no storage directory could be created");
        placed.internalName = Core::UuidUtils::CreateRandomUuid();
        placed.internalDir = storageDir->internalDir;
        const auto targetPath = Core::DirUtils::CreateFilePath(storageDir->root, placed.internalName);

        std::filesystem::create_hard_link(sourcePath, targetPath, ec);
        if (!ec) {
            // The link is a directory entry; persisted like a new file, so it survives a crash.
            if (!persistObjectFile(targetPath, "key: " + source.key)) throw std::runtime_error("could not persist link for key " + source.key);
            return Placed::Linked;
        }

        // Most often the target storage directory is on another file system than the source's
        // file (EXDEV), which no link can cross. A real copy then, as copy-object makes.
        log_debug << "ESM copy-bucket: hard link refused, copying, key: " << source.key << ", reason: " << ec.message();
        ec.clear();
        std::filesystem::copy_file(sourcePath, targetPath, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec || !persistObjectFile(targetPath, "key: " + source.key)) {
            discardPartialObject(targetPath);
            throw std::runtime_error("could not copy object file for key " + source.key + (ec ? ": " + ec.message() : std::string()));
        }
        return Placed::Copied;
    }

    // Carries out one claimed copy job, page by page, until the source has no key after the cursor.
    static void workCopyJob(const Database::Entity::ESM::CopyJob &job) {

        const auto work = Database::BackgroundWork::Begin("esm");
        std::thread([job, work] {
            const auto &worker = Database::InstanceName();
            const auto repo = Database::RepositoryFactory::instance().esmRepository();
            try {
                log_info << "ESM bucket copy started, jobId: " << job.jobId << ", from: " << job.sourceErn << ", to: " << job.targetErn
                        << ", after key: '" << job.lastKey << "', worker: " << worker;

                std::string cursor = job.lastKey;
                long copied = job.copiedObjects, linked = job.linkedObjects, skipped = job.skippedObjects;
                while (true) {
                    // Read every page, so a target deleted while the copy runs stops it within one.
                    const auto target = repo->findBucketByErn(job.targetErn);
                    if (!target.has_value()) {
                        log_warning << "ESM bucket copy stopped, the target bucket is gone, jobId: " << job.jobId;
                        repo->finishCopyJob(job.jobId, "the target bucket was deleted while the copy ran");
                        return;
                    }

                    const auto page = repo->listObjectsAfter(job.sourceErn, cursor, kCopyPageSize);
                    if (page.empty()) break;

                    long pageCopied = 0, pageSize = 0, pageLinked = 0, pageSkipped = 0, pageMarkers = 0;
                    for (const auto &source: page) {
                        // Archived objects are in a zip, not a file of their own; restore first.
                        if (source.lifecycleState == Database::Entity::ESM::LifecycleState::ARCHIVED) {
                            log_info << "ESM copy-bucket: archived object skipped, key: " << source.key;
                            ++pageSkipped;
                            continue;
                        }
                        // Already there: placed by a worker that stopped mid-page, or written by
                        // somebody since. Never overwritten - the target may have been in use.
                        if (repo->findObjectByBucketAndKey(target->ern, source.key).has_value()) continue;

                        Database::Entity::ESM::Object placed;
                        const auto how = placeCopiedObject(source, *target, placed);
                        if (!how.has_value()) {
                            ++pageSkipped;
                            continue;
                        }
                        const auto stored = repo->upsertObject(placed);
                        if (*how == Placed::Marker) {
                            ++pageMarkers;
                        } else {
                            pageSize += stored.size;
                            if (*how == Placed::Linked) ++pageLinked;
                        }
                        ++pageCopied;
                        if (job.notify) publishObjectEvent(kObjectCreated, stored, target, job.userId);
                    }

                    // The counters as the copy goes, so get-bucket-size on the target shows progress.
                    repo->adjustBucketCounters(target->ern, pageSize, pageCopied - pageMarkers, pageMarkers);
                    cursor = page.back().key;
                    copied += pageCopied;
                    linked += pageLinked;
                    skipped += pageSkipped;

                    if (!repo->heartbeatCopyJob(job.jobId, worker, cursor, pageCopied, pageSize, pageLinked, pageSkipped)) {
                        // Taken over while this worker was slow: the new owner carries on from the
                        // cursor, and redoes nothing because existing keys are skipped.
                        log_warning << "ESM bucket copy handed over, jobId: " << job.jobId << ", worker: " << worker;
                        return;
                    }
                }

                repo->finishCopyJob(job.jobId, "");
                log_info << "ESM bucket copy finished, jobId: " << job.jobId << ", to: " << job.targetErn << ", objects: " << copied
                        << ", hard-linked: " << linked << ", skipped: " << skipped;

            } catch (const std::exception &e) {
                // Left claimed, so the sweep resumes it from the cursor once the claim goes stale -
                // a full disk or a database that went away for a moment is not the end of the copy.
                log_error << "ESM bucket copy failed, will be resumed, jobId: " << job.jobId << ", error: " << e.what();
            }
        }).detach();
    }

    // Picks up a copy nobody is working on, and clears out copies that finished long ago.
    static void resumeAbandonedCopyJob() {
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        std::ignore = repo->deleteFinishedCopyJobs(std::chrono::system_clock::now() - kCopyJobRetention);
        const auto claimed = repo->claimCopyJob(Database::InstanceName(), std::chrono::seconds(PurgeClaimStaleSeconds()));
        if (!claimed.has_value()) return;
        log_info << "ESM resuming an abandoned bucket copy, jobId: " << claimed->jobId << ", after key: '" << claimed->lastKey
                << "', copied so far: " << claimed->copiedObjects;
        workCopyJob(*claimed);
    }

    static boost::json::object describeCopyJob(const Database::Entity::ESM::CopyJob &job) {
        boost::json::object result{
            {"jobId", job.jobId},
            {"sourceErn", job.sourceErn},
            {"targetErn", job.targetErn},
            {"state", job.finished.has_value() ? (job.error.empty() ? "FINISHED" : "FAILED") : "RUNNING"},
            {"copiedObjects", job.copiedObjects},
            {"copiedSize", job.copiedSize},
            {"linkedObjects", job.linkedObjects},
            {"skippedObjects", job.skippedObjects},
            {"lastKey", job.lastKey},
            {"started", Core::DateTimeUtils::ToISO8601(job.created)},
            {"modified", Core::DateTimeUtils::ToISO8601(job.modified)}
        };
        if (job.finished.has_value()) result["finished"] = Core::DateTimeUtils::ToISO8601(*job.finished);
        if (!job.error.empty()) result["error"] = job.error;
        return result;
    }

    // A new bucket configured like an existing one, and its objects copied into it in the background.
    //
    // The bucket is created at once - with the source's encryption key, versioning, lifecycle rules,
    // priority, tags and internal flag - so the answer can name it, and so its counters show the
    // copy's progress. The objects follow, as a CopyJob any instance can resume. Versions are not
    // copied: the copy is of what the bucket holds now, not of how it came to hold it.
    static response<string_body> handleCopyBucket(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "copy-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EsmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &obj = jv.as_object();

        const auto sourceErn = Core::GetStringValue(jv, "ern");
        const auto newName = Core::GetStringValue(jv, "newName");
        const auto notify = obj.contains("notify") && obj.at("notify").is_bool() && obj.at("notify").as_bool();
        if (sourceErn.empty() || newName.empty()) return EsmServer::ErrorResponse(req, status::bad_request, "ern and newName are required");

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto source = repo->findBucketByErn(sourceErn);
        if (!source.has_value()) return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + sourceErn);
        if (source->accountId != auth.user->accountId) {
            return EsmServer::ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, sourceErn)) return *denied;

        // In the source's namespace, beside it - the pair the new ERN is made from.
        if (repo->findBucketByName(source->accountId, source->nameSpace, newName).has_value()) {
            return EsmServer::ErrorResponse(req, status::conflict, "Bucket already exists, name: " + newName);
        }
        // Checked now rather than discovered by the worker: a bucket encrypted under a key that is
        // revoked or gone could be created, but nothing could ever be written into it.
        if (const auto keyLookup = writeKeyForBucket(*source); !keyLookup.error.empty()) {
            return EsmServer::ErrorResponse(req, status::conflict, keyLookup.error);
        }

        Database::Entity::ESM::Bucket target = *source;
        target.oid.clear();
        target.name = newName;
        target.ern = Core::createEsmBucketErn(source->accountId, source->nameSpace, newName);
        target.owner = auth.user->userId;
        target.size = target.objects = target.directories = 0;
        // A copy that starts out stopped would hold every event it raises until somebody noticed.
        target.stopped = false;
        // Not declared by the application that declared the source: the copy is the caller's.
        target.tags.erase(Database::Entity::EAP::Infrastructure::kOwnerTag);
        target.created = target.modified = std::chrono::system_clock::now();
        const auto created = repo->upsertBucket(target);
        log_info << "ESM bucket created as a copy, from: " << source->ern << ", ern: " << created.ern;
        Database::EventBus::instance().Publish(
            "esm.bucket.modified",
            boost::json::value{{"ern", created.ern}, {"name", created.name}, {"accountId", created.accountId}, {"region", created.region}},
            "esm");

        // Written down before the work starts, as a purge is - see removeBucketObjectsInBackground().
        Database::Entity::ESM::CopyJob job;
        job.jobId = Core::UuidUtils::CreateRandomUuid();
        job.sourceErn = source->ern;
        job.targetErn = created.ern;
        job.userId = auth.user->userId;
        job.notify = notify;
        job.claimedBy = Database::InstanceName();
        job.claimedAt = std::chrono::system_clock::now();
        const auto stored = repo->upsertCopyJob(job);
        workCopyJob(stored);

        return EsmServer::JsonResponse(req, status::accepted,
                                       boost::json::serialize(boost::json::object{
                                           {"name", created.name},
                                           {"ern", created.ern},
                                           {"jobId", stored.jobId},
                                           {"sourceObjects", source->objects},
                                           {"sourceSize", source->size}
                                       }));
    }

    // How a copy is getting on, or how it went - for a week after it finished.
    static response<string_body> handleGetCopyJob(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-copy-job");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;
        const auto jobId = Core::GetStringValue(jv, "jobId");
        if (jobId.empty()) return EsmServer::ErrorResponse(req, status::bad_request, "jobId is required");

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto job = repo->findCopyJob(jobId);
        // Answered as absent unless the caller may see the target: a job id is not a credential.
        const auto target = job.has_value() ? repo->findBucketByErn(job->targetErn) : std::nullopt;
        if (!job.has_value() || (target.has_value() && target->accountId != auth.user->accountId)) {
            return EsmServer::ErrorResponse(req, status::not_found, "Copy job not found, jobId: " + jobId);
        }
        if (target.has_value()) {
            if (const auto denied = denyUngrantedBucket(req, auth, target->ern)) return *denied;
        }
        return EsmServer::JsonResponse(req, status::ok, boost::json::serialize(describeCopyJob(*job)));
    }

    // Re-announces every object under prefix, as though each had just been uploaded. Shared by
    // the synchronous and background paths of touch-object so both do exactly the same thing.
    static long touchBucketObjects(const std::string &bucketErn, const std::string &prefix,
                                   const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                   const std::string &userId,
                                   const Database::MatchType matchType = Database::MatchType::Prefix) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        // Directories excluded: they are zero-byte markers an upload never announces either, so
        // including them would send subscribers events they have never seen for these keys.
        const auto objects = repo->listObjects(bucketErn, prefix, -1, -1, "", "asc", false, matchType);

        long announced = 0;
        for (const auto &object: objects) {

            // An object still being uploaded is excluded for exactly the reason a directory is: it
            // has never been announced. Its created event is published when complete-upload
            // finishes, so a touch is the only thing that would ever tell a subscriber about a key
            // whose bytes are not there yet - and get-object then refuses it with 409, which
            // reaches the subscriber as a handler failure on work it was never meant to be given.
            //
            // Observed: a touch of this kind over a bucket of 882,287 objects caught the five that
            // happened to be mid-upload, and every listener that picked one up failed on it.
            if (!Database::Entity::ESM::IsDownloadable(object.status)) continue;
            // Nor an archived one, for the same reason: get-object would refuse it.
            if (object.lifecycleState == Database::Entity::ESM::LifecycleState::ARCHIVED) continue;

            publishObjectEvent(kObjectCreated, object, bucket, userId);
            ++announced;
        }
        return announced;
    }

    // Runs touchBucketObjects() on a detached thread.
    //
    // The same bargain removeBucketObjectsInBackground() makes, for the same reason: a bucket with
    // a million objects is a million notifications, which is minutes to hours - far longer than
    // the gateway's backend timeout. Inline, the caller waits for all of it and gets a timeout
    // anyway, with the announcing continuing invisibly behind the abandoned request. Handing it to
    // a thread makes that honest.
    //
    // Nothing here is resumable, unlike a purge: a touch changes nothing, so a run that stops
    // halfway has simply announced fewer objects, and asking again announces all of them - the
    // ones already sent for a second time. That is the same replay the command always is, and why
    // its consumers have to be idempotent whether it runs to completion or not.
    static void touchBucketObjectsInBackground(const std::string &bucketErn, const std::string &prefix,
                                               const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                               const std::string &userId,
                                               const Database::MatchType matchType = Database::MatchType::Prefix) {

        const auto work = Database::BackgroundWork::Begin("esm");
        std::thread([bucketErn, prefix, bucket, userId, matchType, work] {
            try {
                log_info << "ESM background touch started, ern: " << bucketErn << ", prefix: " << prefix
                        << (matchType == Database::MatchType::Regex ? " (regex)" : "");
                const auto touched = touchBucketObjects(bucketErn, prefix, bucket, userId, matchType);
                log_info << "ESM background touch finished, ern: " << bucketErn << ", objects: " << touched;

            } catch (const std::exception &e) {
                // Nothing above this catch: an exception escaping a detached thread's entry
                // function calls std::terminate() and takes the whole module down.
                log_error << "ESM background touch failed, ern: " << bucketErn << ", error: " << e.what();
            }
        }).detach();
    }

    // Runs removeObjectsByKey() on a detached thread, adjusting the bucket's counters afterwards.
    // The same bargain removeBucketObjectsInBackground() makes, and for the same reason: a long
    // enough list of keys outlasts the request that asked for it.
    static void removeObjectsByKeyInBackground(const std::string &bucketErn, const std::vector<std::string> &keys,
                                               const std::optional<Database::Entity::ESM::Bucket> &bucket,
                                               const std::string &userId) {

        const auto work = Database::BackgroundWork::Begin("esm");
        std::thread([bucketErn, keys, bucket, userId, work] {
            try {
                log_info << "ESM background delete started, ern: " << bucketErn << ", keys: " << keys.size();
                const auto removed = removeObjectsByKey(bucketErn, keys, bucket, userId);

                // Adjusted in the database, for the same reason as the background removal above:
                // time has passed and this thread is not the only writer.
                Database::RepositoryFactory::instance().esmRepository()->adjustBucketCounters(
                    bucketErn, -removed.size, -removed.count, -removed.directories);
                log_info << "ESM background delete finished, ern: " << bucketErn << ", count: " << removed.count << ", size: " << removed.size;

            } catch (const std::exception &e) {
                // Nothing above this catch: an exception escaping a detached thread's entry
                // function calls std::terminate() and takes the whole module down.
                log_error << "ESM background delete failed, ern: " << bucketErn << ", error: " << e.what();
            }
        }).detach();
    }

    // ── Bucket subscriptions ─────────────────────────────────────────────────
    // Fans out to every subscription of bucketErn - one EventBus event per subscription, so a
    // subscribing instance (any one of them, via the claim mechanism) delivers it. Type SQS goes
    // straight to an EQS queue (event "esm.subscription.delivery", consumed by EqsServer's
    // handleSubscriptionDelivery); type SNS goes to an ENS topic (event
    // "esm.subscription.publication", consumed by EnsServer's handleObjectPublishedNotification,
    // which publishes it as a regular topic message and lets ENS's own subscription fan-out take
    // it from there).
    //
    // These two are named for the delivery rather than for the object because that is what they
    // are: each carries a queue or topic to put a notification into, and is addressed to the one
    // module that can do it. The object events above are the domain events, which anything - a
    // module, an application - may subscribe to.
    // Delivers one object event to the bucket's subscriptions, to whichever of them asked for it.
    //
    // Filtered here, where the event is published, rather than by the subscriber: a subscription
    // that wants one directory of one bucket should not have every other object queued up in front
    // of it and thrown away on arrival. That is what the event service did for its subscribers, and
    // it is what a queue-backed subscription needs in order to replace it.
    static void notifyBucketSubscriptions(const std::string &eventType, const std::string &bucketErn, const std::string &key,
                                          const std::string &ern, const long size, const std::string &contentType,
                                          const std::string &md5Sum, const std::string &versionId, const bool directory,
                                          const boost::json::object &attributes,
                                          const boost::json::object &systemAttributes,
                                          const std::string &bucketPriority,
                                          const std::vector<Database::Entity::ESM::Subscription> *resolved,
                                          const std::string &heldBy) {

        // Looked up here for a single object event, handed in for a page of them - see
        // publishObjectEvent. Same list either way; the only difference is how often it is asked
        // for.
        std::vector<Database::Entity::ESM::Subscription> own;
        if (resolved == nullptr) {
            own = Database::RepositoryFactory::instance().esmRepository()->listSubscriptionsBySourceErnCached(bucketErn);
            resolved = &own;
        }
        const auto &subscriptions = *resolved;
        if (subscriptions.empty()) return;

        boost::json::object notification = {
            {"eventType", eventType},
            {"bucketErn", bucketErn},
            {"key", key},
            {"ern", ern},
            {"size", size},
            {"contentType", contentType},
            {"md5Sum", md5Sum},
            {"attributes", attributes},
            {"systemAttributes", systemAttributes},
        };
        // See publishObjectEvent: only in a versioned bucket, so other events keep their shape.
        if (!versionId.empty()) notification["versionId"] = versionId;
        const auto body = boost::json::serialize(notification);

        for (const auto &subscription: subscriptions) {

            // Empty means every event type, which is what a subscription written before these
            // filters existed carries - and what it already behaved like.
            if (!subscription.eventTypes.empty()
                && std::ranges::find(subscription.eventTypes, eventType) == subscription.eventTypes.end()) {
                continue;
            }
            if (!subscription.prefix.empty() && !key.starts_with(subscription.prefix)) {
                continue;
            }
            // A directory marker is an object like any other to ESM, and noise to most subscribers.
            if (directory && !subscription.directories) {
                continue;
            }

            // Where it is going travels on the envelope; the payload is the message and nothing
            // else. A consumer hands the body on unchanged, so anything of ours mixed into it
            // would end up in somebody's queue.
            const Database::EventBus::Delivery delivery{
                .targetErn = subscription.targetErn,
                .sourceErn = bucketErn,
                .messageId = Core::UuidUtils::CreateRandomUuid(),
                .heldBy = heldBy
            };

            // The object's attributes travel with the delivery, which is the whole point of them:
            // whatever put the object in the bucket knows things about it that the bucket cannot
            // express - which datenlieferant it came from, how urgent it is - and a subscriber
            // that has to fetch the object to find out has been told the wrong thing.
            // The bucket's own priority, for the queue on the other side to weigh against the
            // object's. Sent as the bucket stored it rather than resolved here: ESM would have to
            // parse a Variant out of the system attributes to compare the two, and priority means
            // nothing to a bucket - see EqsServer::handleSubscriptionDelivery, which already reads
            // both and is the one place that has a queue to apply them to. Omitted entirely when
            // the bucket says nothing, so an event looks exactly as it did before.
            boost::json::object payloadObject{
                {"body", body},
                {"attributes", attributes},
                {"systemAttributes", systemAttributes}
            };
            if (!bucketPriority.empty()) payloadObject["bucketPriority"] = bucketPriority;
            const boost::json::value payload = payloadObject;

            if (subscription.type == "SQS") {
                Database::EventBus::instance().Publish("esm.subscription.delivery", payload, "esm", delivery);
            } else if (subscription.type == "SNS") {
                Database::EventBus::instance().Publish("esm.subscription.publication", payload, "esm", delivery);
            }
        }
    }

    // ── Action handlers ──────────────────────────────────────────────────────
    // Each handler parses whatever fields it needs out of the JSON request body.
    // Return a fully formed HTTP response.

    response<string_body> EsmServer::handleCreateBucket(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CreateBucketRequest>(jv);

        const auto ns = std::string(req["x-euclid-namespace"]);

        Database::Entity::ESM::Bucket bucket;
        bucket.name = request.name;
        bucket.ern = Core::createEsmBucketErn(auth.user->accountId, ns, request.name);
        bucket.region = auth.user->region;
        bucket.accountId = auth.user->accountId;
        bucket.nameSpace = ns;
        bucket.owner = auth.user->userId;
        bucket.internal = request.internal;

        // Refused rather than ignored, and before the bucket exists: a create that quietly dropped a
        // priority it did not understand would leave a bucket looking configured and behaving as
        // though it were not.
        if (!request.priority.empty()) {
            const auto parsed = Database::Entity::EQS::TryMessagePriorityFromString(request.priority);
            if (!parsed.has_value()) {
                return ErrorResponse(req, status::bad_request,
                                     R"(priority must be "LOW", "MEDIUM" or "HIGH", not ")" + request.priority + R"(")");
            }
            bucket.priority = Database::Entity::EQS::MessagePriorityToString(*parsed);
        }

        const auto saved = Database::RepositoryFactory::instance().esmRepository()->upsertBucket(bucket);
        log_info << "ESM bucket created, ern: " << bucket.ern;

        // accountId is what keeps this event inside the account it belongs to: EventBus stores an
        // event that names no account for every subscriber of every account, so a bucket name
        // would otherwise be visible across a shared installation.
        Database::EventBus::instance().Publish(
            "esm.bucket.modified",
            boost::json::value{
                {"ern", saved.ern}, {"name", saved.name},
                {"accountId", saved.accountId}, {"region", saved.region}
            },
            "esm");

        Dto::ESM::CreateBucketResponse response;
        applyMetadata(response, *auth.user);
        response.name = saved.name;
        response.ern = saved.ern;

        return JsonResponse(req, status::ok, response.toJson());
    }

    response<string_body> EsmServer::handleListBuckets(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-buckets");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::ListBucketsRequest>(jv);

        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(request.prefix, request.matchType, matchType)) {
            return ErrorResponse(req, status::bad_request, *error);
        }
        const auto ns = std::string(req["x-euclid-namespace"]);

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        // euclid's own buckets are plumbing - the one applications are deployed from, and whatever
        // else the modules give themselves - and a user has no business seeing them among their
        // own. An administrator may ask, because for them the installation itself is the subject;
        // the ask is silently dropped for everyone else rather than answered with a 403, since the
        // request is otherwise perfectly valid and the buckets they asked about are none of theirs.
        const auto includeInternal = request.includeInternal && Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), auth.user->userId);

        const std::vector<Database::Entity::ESM::Bucket> buckets = repo->listBuckets(auth.user->accountId, ns, request.prefix, request.pageSize, request.pageIndex, request.sortColumn, request.sortDirection, includeInternal, matchType);
        log_info << "ESM bucket list, count: " << buckets.size();

        Dto::ESM::ListBucketsResponse response;
        applyMetadata(response, *auth.user);
        response.buckets = Dto::ESM::EsmMapper::toDto(buckets);
        response.total = repo->countBuckets(auth.user->accountId, ns, request.prefix, includeInternal, matchType);

        return JsonResponse(req, status::ok, response.toJson());
    }

    response<string_body> EsmServer::handleGetBucket(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::GetBucketRequest>(jv);
        if (request.ern.empty() && request.name.empty()) {
            return ErrorResponse(req, status::bad_request, "Either ern or name is required");
        }

        // A name is resolved in the caller's own account and namespace - the pair create-bucket
        // built the ERN from - so it means "my bucket of that name" and cannot reach another
        // account's bucket called the same thing. An ERN names one bucket in the installation and
        // is taken as given.
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto bucket = request.ern.empty()
                                ? repo->findBucketByName(auth.user->accountId, ns, request.name)
                                : repo->findBucketByErn(request.ern);

        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found,
                                 request.ern.empty()
                                     ? "Bucket not found, name: " + request.name
                                     : "Bucket not found, ern: " + request.ern);
        }

        // Held to the same grants as anything else that names a bucket: a principal whose grants
        // name particular buckets is not told about the ones it was not given, and one that names
        // no resources at all is unrestricted, as everywhere else.
        if (const auto denied = denyUngrantedBucket(req, auth, bucket->ern)) return *denied;

        log_debug << "ESM get bucket, ern: " << bucket->ern;

        Dto::ESM::GetBucketResponse response;
        applyMetadata(response, *auth.user);
        response.bucket = Dto::ESM::EsmMapper::toDto(*bucket);

        return JsonResponse(req, status::ok, response.toJson());
    }

    response<string_body> EsmServer::handleGetBucketErn(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-bucket-ern");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::GetBucketErnRequest>(jv);

        // Resolved against the caller's own account and namespace, the same pair create-bucket
        // built the ERN from - a bare name means "my bucket of that name", and cannot reach into
        // another account's or another namespace's bucket of the same name.
        const auto ns = std::string(req["x-euclid-namespace"]);
        const std::optional<Database::Entity::ESM::Bucket> bucket = Database::RepositoryFactory::instance().esmRepository()->findBucketByName(auth.user->accountId, ns, request.name);
        log_debug << "EMS bucket ERN, name: " << request.name << ", ern: " << (bucket.has_value() ? bucket->ern : "(none)");

        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, name: " + request.name);
        }

        Dto::ESM::GetBucketErnResponse response;
        applyMetadata(response, *auth.user);
        response.ern = bucket->ern;

        return JsonResponse(req, status::ok, response.toJson());
    }

    response<string_body> EsmServer::handleGetBucketSize(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-bucket-size");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::GetBucketSizeRequest>(jv);

        const std::optional<Database::Entity::ESM::Bucket> bucket = Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(request.ern);
        // Checked before it is read: this used to log bucket->size first, which for a bucket that
        // does not exist dereferenced an empty optional.
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.ern);
        }
        // And held to the caller's grants like every other read of a bucket, which it was not.
        if (const auto denied = denyUngrantedBucket(req, auth, request.ern)) return *denied;
        log_debug << "ESM bucket size, ern: " << request.ern << ", size: " << bucket->size;

        Dto::ESM::GetBucketSizeResponse response;
        applyMetadata(response, *auth.user);
        response.ern = bucket->ern;
        response.size = bucket->size;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // One object's size, in bytes, without fetching it.
    //
    // Named either way a caller is likely to hold it: by the object's ERN, or by its bucket and key
    // - the bucket by name or ERN, resolved like every other bucketErn. An object whose upload has
    // not finished has no size worth reporting yet, so it is answered as get-object answers it.
    response<string_body> EsmServer::handleGetObjectSize(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-object-size");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        const auto bucketErn = Core::GetStringValue(jv, "bucketErn");
        const auto key = Core::GetStringValue(jv, "key");
        if (ern.empty() == (bucketErn.empty() || key.empty())) {
            return ErrorResponse(req, status::bad_request, "name the object either by ern, or by bucketErn and key");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        // By bucket and key, the grant is checked before the lookup, so a caller without one
        // cannot learn which keys exist; by ERN the bucket is only known once the object is found.
        if (!bucketErn.empty()) {
            if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;
        }
        const auto object = ern.empty() ? repo->findObjectByBucketAndKey(bucketErn, key) : repo->findObjectByErn(ern);
        if (!object.has_value()) {
            return ErrorResponse(req, status::not_found, ern.empty()
                                                             ? "Object not found, bucket: " + bucketErn + ", key: " + key
                                                             : "Object not found, ern: " + ern);
        }
        if (!ern.empty()) {
            if (const auto denied = denyUngrantedBucket(req, auth, object->bucketErn)) return *denied;
        }
        if (!Database::Entity::ESM::IsDownloadable(object->status)) {
            return ErrorResponse(req, status::conflict,
                                 "Object has no final size yet, status: " + Database::Entity::ESM::ObjectStatusToString(object->status));
        }

        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", object->ern},
                                {"bucketErn", object->bucketErn},
                                {"key", object->key},
                                {"size", static_cast<std::int64_t>(object->size)}
                            }));
    }

    response<string_body> EsmServer::handleDeleteBucket(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::DeleteBucketRequest>(jv);

        // Checked here for the same reason purge-bucket checks it, and more so: this is the most
        // destructive thing a caller can ask ESM for, and it now takes the bucket's objects with
        // it. A principal whose grants name particular buckets is held to them; one that names no
        // resources at all is unrestricted, as everywhere else, so nothing that worked before
        // stops working.
        if (const auto denied = denyUngrantedBucket(req, auth, request.ern)) return *denied;

        log_info << "ESM bucket deleted, ern: " << request.ern;

        // Read before it is gone: the event says which bucket and whose, and after the delete
        // there is nothing left to say it with - the same reason delete-object looks its object up
        // first.
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(request.ern);

        // "Remove it only if nothing is using it" - what an automated caller means, as opposed to
        // an operator who has decided that the contents go too. Counted rather than read off
        // Bucket::objects: that counter is maintained alongside the objects and a drift in it
        // would decide this, which is not a thing to be wrong about. Directories count, because a
        // directory marker is an object somebody's transfer client can see.
        if (request.ifEmpty) {
            if (!bucket.has_value()) return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.ern);

            if (const auto remaining = repo->countObjects(request.ern, "", true); remaining > 0) {
                log_info << "ESM bucket not deleted, ern: " << request.ern << ", ifEmpty requested and objects remain: " << remaining;
                return ErrorResponse(req, status::conflict,
                                     "Bucket is not empty: " + std::to_string(remaining) +
                                     " object(s) remain. Delete them first, or delete the bucket without ifEmpty.");
            }
        }

        // A bucket big enough to be worth emptying in the background is emptied in the background,
        // and the bucket itself goes when that finishes - so it stays listed, and still deletable,
        // until it is genuinely gone.
        //
        // ifEmpty has already established there is nothing to empty, so it never takes this path:
        // a background job to remove no objects is a job that exists only to be waited on, and the
        // bucket would stay listed until it finished.
        if (!request.ifEmpty && Core::GetBoolValue(jv, "async")) {
            const auto jobId = removeBucketObjectsInBackground(request.ern, "", auth.user->userId, true);
            return JsonResponse(req, status::accepted, boost::json::serialize(boost::json::object{
                                    {"ern", request.ern},
                                    {"async", true},
                                    {"jobId", jobId},
                                    {"objects", bucket.has_value() ? bucket->objects : 0}
                                }));
        }

        // The objects go with it. Nothing else ever would: an object is only ever reached through
        // its bucket, so a row left behind here is unreachable for good, and the file it names is
        // disk nothing accounts for. No counters to adjust, unlike purge-bucket - the bucket whose
        // counters they are is about to be deleted.
        // Nothing to remove when ifEmpty got this far, and "remove nothing" still means walking the
        // object collection a page at a time to establish it.
        const auto removed = request.ifEmpty
                                 ? RemovedObjects{}
                                 : removeBucketObjects(request.ern, "", bucket, auth.user->userId);
        if (removed.count > 0)
            log_info << "ESM bucket objects deleted, ern: " << request.ern << ", count: " << removed.count << ", size: " << removed.size;

        repo->deleteBucketByErn(request.ern);

        // The gap between counting and deleting is small and real: a transfer server delivering
        // into this bucket can land an object inside it. That object is now unreachable - an object
        // is only ever found through its bucket - and the file it names is disk nothing accounts
        // for. So the bucket is put back and the caller told it is not empty, which is what it
        // asked to be told. Checking afterwards rather than locking beforehand because the delivery
        // that matters is the one that arrives *during* this, and no check before it can see that.
        if (request.ifEmpty) {
            if (const auto arrived = repo->countObjects(request.ern, "", true); arrived > 0) {
                auto restored = *bucket; // upsertBucket takes it by non-const reference
                std::ignore = repo->upsertBucket(restored);
                log_warning << "ESM bucket delete undone, ern: " << request.ern
                        << ", objects arrived while it was being deleted: " << arrived;
                return ErrorResponse(req, status::conflict,
                                     "Bucket is not empty: " + std::to_string(arrived) +
                                     " object(s) arrived while it was being deleted.");
            }
        }

        Database::EventBus::instance().Publish(
            "esm.bucket.deleted",
            boost::json::value{
                {"ern", request.ern},
                {"name", bucket.has_value() ? bucket->name : std::string()},
                {"accountId", bucket.has_value() ? bucket->accountId : std::string()},
                {"region", bucket.has_value() ? bucket->region : std::string()}
            },
            "esm");

        return JsonResponse(req, status::ok);
    }

    // Stores a small object in a single request/response round trip, skipping the
    // create-upload/upload-part/complete-upload dance entirely. Worthwhile for objects that fit
    // under the client's chosen part size, where multipart buys nothing (there's only ever one
    // part) but still costs three requests plus staging-then-assembling-then-discarding a scratch
    // file for no reason. Internal to the CLI/Java client's upload path - "upload-file" picks
    // between this and the multipart flow based on the source file's size, invisibly to the caller
    // either way.
    //
    // Like upload-part, this does NOT conform to the JSON request convention used elsewhere -
    // bucketErn/key travel as headers and the body is the object's raw bytes - but unlike
    // upload-part its *response* is still JSON: reuses Dto::ESM::CompleteUploadResponse as-is,
    // since "here's the object that now exists" has the same shape whether it was assembled from
    // multipart parts or written in one shot (status here is "COMPLETED" rather than "UPLOADED",
    // since there's no post-processing left to do once this returns - content type/MD5 are already
    // known).
    // Renaming a bucket is not an edit of one field. A bucket's name is in its ERN, every object
    // carries that ERN, and every object's own ERN carries the bucket's name as well - so the name
    // is written in as many places as the bucket has objects, and all of them have to move
    // together or the bucket stops being findable from its contents.
    //
    // What this deliberately does not do is repoint the things outside ESM that name the bucket.
    // A transfer server points at a bucket ERN, and rewriting another module's definition from
    // here would leave ETS with a record it never agreed to - so a bucket a transfer server is
    // serving is refused instead, and the operator moves the server with "ets update-server".
    // Announces objects that are already there, as though each had just been uploaded.
    //
    // A notification can go missing in ways an object never does: the consumer was down and its
    // subscription was live rather than durable, its queue was deleted with deliveries still
    // queued for it, or the subscription was created after the objects had already arrived. In
    // every one of those the data is intact and only the announcement was lost, and re-uploading
    // gigabytes to re-send a few kilobytes of notification is the wrong repair.
    //
    // So nothing about the object changes - not a byte, not its modified time. "Touch" here means
    // what it does to listeners, not what it does to storage, because a timestamp is something
    // consumers compare against and moving it would make this destructive in exactly the way it
    // is trying not to be.
    response<string_body> EsmServer::handleTouchObject(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "touch-object");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto bucketErn = Core::GetStringValue(jv, "ern");
        const auto prefix = Core::GetStringValue(jv, "prefix");
        const auto matchTypeName = Core::GetStringValue(jv, "matchType");
        if (bucketErn.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        Database::MatchType matchType{};
        if (const auto error = ParseBulkMatch(prefix, matchTypeName, matchType)) {
            return ErrorResponse(req, status::bad_request, *error);
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucketErn);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        if (Core::GetBoolValue(jv, "async")) {

            // Counted rather than listed, so the answer can say how much was started without
            // paying for the listing twice - the thread does its own.
            const auto pending = repo->countObjects(bucketErn, prefix, false, matchType);
            touchBucketObjectsInBackground(bucketErn, prefix, bucket, auth.user->userId, matchType);

            return JsonResponse(req, status::accepted, boost::json::serialize(boost::json::object{
                                    {"ern", bucketErn},
                                    {"bucketName", bucket->name},
                                    {"prefix", prefix},
                                    {"matchType", matchTypeName},
                                    {"async", true},
                                    {"objects", pending}
                                }));
        }

        const auto touched = touchBucketObjects(bucketErn, prefix, bucket, auth.user->userId, matchType);
        log_info << "ESM TouchObject, bucket: " << bucket->name << ", prefix: " << prefix
                << (matchTypeName.empty() ? "" : ", matchType: " + matchTypeName) << ", objects: " << touched;

        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", bucketErn},
                                {"bucketName", bucket->name},
                                {"prefix", prefix},
                                {"matchType", matchTypeName},
                                {"objects", touched}
                            }));
    }

    // Marks a bucket as euclid's own plumbing, or stops doing so.
    //
    // Separate from create-bucket because the bucket this exists for usually predates anybody
    // thinking about it - the artifact bucket applications are deployed from is made once, by
    // hand, long before it becomes clutter in somebody's listing. Reversible for the same reason:
    // a flag that can only be set is one nobody dares set.
    response<string_body> EsmServer::handleSetBucketInternal(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-bucket-internal");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        // Absent means true: the command exists to hide a bucket, and asking for it by name
        // without saying so is asking for that.
        const auto *flag = jv.as_object().if_contains("internal");
        const bool internal = !flag || !flag->is_bool() || flag->as_bool();

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, ern)) return *denied;

        bucket->internal = internal;
        const auto stored = repo->upsertBucket(*bucket);

        log_info << "ESM bucket internal flag set, bucket: " << stored.name << ", internal: " << internal;

        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", stored.ern},
                                {"name", stored.name},
                                {"internal", stored.internal}
                            }));
    }

    response<string_body> EsmServer::handleSetBucketVersioning(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-bucket-versioning");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::resolveErn("esm", "bucket", callerAccountId(req), std::string(req["x-euclid-namespace"]),
                                          Core::GetStringValue(jv, "ern"));
        if (ern.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        // Either or both, and nothing assumed for the one left out: unlike hiding a bucket, turning
        // versioning on or off is a change somebody may not have meant, and the two cost very
        // different amounts of disk - so a request that only sets the limit leaves it as it is.
        const auto *flag = jv.as_object().if_contains("enabled");
        const auto *limit = jv.as_object().if_contains("maxVersions");
        if (flag != nullptr && !flag->is_bool()) return ErrorResponse(req, status::bad_request, "enabled must be true or false");
        if (limit != nullptr && !(limit->is_int64() || limit->is_uint64())) return ErrorResponse(req, status::bad_request, "maxVersions must be a whole number");
        if (flag == nullptr && limit == nullptr) return ErrorResponse(req, status::bad_request, "enabled (true or false), maxVersions, or both are required");
        std::optional<std::int64_t> maxVersions;
        if (limit != nullptr) {
            maxVersions = limit->is_int64() ? limit->as_int64() : static_cast<std::int64_t>(limit->as_uint64());
            if (*maxVersions < 0) return ErrorResponse(req, status::bad_request, "maxVersions must be 0 (keep every version) or more");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, ern)) return *denied;

        if (flag != nullptr) bucket->versioning = flag->as_bool();
        if (maxVersions.has_value()) bucket->maxVersions = *maxVersions;
        const auto stored = repo->upsertBucket(*bucket);

        log_info << "ESM bucket versioning set, bucket: " << stored.name << ", versioning: " << stored.versioning
                << ", maxVersions: " << stored.maxVersions;

        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", stored.ern},
                                {"name", stored.name},
                                {"versioning", stored.versioning},
                                {"maxVersions", stored.maxVersions}
                            }));
    }

    response<string_body> EsmServer::handleListObjectVersions(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-object-versions");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto bucketErn = Core::resolveErn("esm", "bucket", callerAccountId(req), std::string(req["x-euclid-namespace"]),
                                                Core::GetStringValue(jv, "bucketErn"));
        const auto key = Core::GetStringValue(jv, "key");
        if (bucketErn.empty() || key.empty()) return ErrorResponse(req, status::bad_request, "bucketErn and key are required");

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucketErn);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        // The key's ERN is what versions are kept under, and it is derived rather than looked up:
        // a key whose current object was deleted with --version-id down to nothing has no row, and
        // nothing left to list either - but one that still has a current object names it here.
        const auto current = repo->findObjectByBucketAndKey(bucketErn, key);
        const auto ern = current.has_value()
                             ? current->ern
                             : Core::createEsmObjectErn(bucket->accountId, bucket->nameSpace, bucket->name + "/" + key);
        const auto versions = repo->listObjectVersions(ern);
        if (!current.has_value() && versions.empty()) {
            return ErrorResponse(req, status::not_found, "Object not found, bucket: " + bucketErn + ", key: " + key);
        }

        const auto describe = [](const Database::Entity::ESM::Object &object, const bool latest) {
            return boost::json::object{
                {"versionId", object.versionId},
                {"latest", latest},
                {"size", object.size},
                {"md5Sum", object.md5Sum},
                {"contentType", object.contentType},
                {"status", Database::Entity::ESM::ObjectStatusToString(object.status)},
                {"lifecycleState", Database::Entity::ESM::LifecycleStateToString(object.lifecycleState)},
                {"owner", object.owner},
                {"modified", Core::DateTimeUtils::ToISO8601(object.modified)},
            };
        };

        boost::json::array list;
        if (current.has_value()) list.push_back(describe(*current, true));
        for (const auto &version: versions) list.push_back(describe(version, false));

        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"bucketErn", bucketErn},
                                {"key", key},
                                {"ern", ern},
                                {"versioning", bucket->versioning},
                                {"maxVersions", bucket->maxVersions},
                                {"versions", list},
                                {"total", static_cast<std::int64_t>(list.size())}
                            }));
    }

    response<string_body> EsmServer::handleSetBucketPriority(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-bucket-priority");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        // An empty priority is how it is cleared, and it has to be expressible: a bucket that says
        // nothing leaves the target queue's own default in force, and there would otherwise be no
        // way back to that once a priority had been set.
        const auto priority = Core::GetStringValue(jv, "priority");
        if (!priority.empty() && !Database::Entity::EQS::TryMessagePriorityFromString(priority).has_value()) {
            return ErrorResponse(req, status::bad_request,
                                 R"(priority must be "LOW", "MEDIUM" or "HIGH", or empty to clear it, not ")" + priority + R"(")");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, ern)) return *denied;

        // Stored uppercased, which is what TryMessagePriorityFromString accepted it as - so a bucket
        // set with "high" reads back "HIGH" and matches what a queue or a message would say.
        bucket->priority = priority.empty()
                               ? std::string{}
                               : Database::Entity::EQS::MessagePriorityToString(
                                   *Database::Entity::EQS::TryMessagePriorityFromString(priority));
        const auto stored = repo->upsertBucket(*bucket);

        log_info << "ESM bucket priority set, bucket: " << stored.name
                << ", priority: " << (stored.priority.empty() ? "(none)" : stored.priority);

        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", stored.ern},
                                {"name", stored.name},
                                {"priority", stored.priority}
                            }));
    }

    // Stops or starts a bucket's events - see Bucket::stopped.
    //
    // Stopping holds every event published about the bucket from now on, and the deliveries to its
    // subscribers that were still waiting; starting releases all of them. The objects are not
    // touched either way. Idempotent: stopping a stopped bucket changes nothing and says so, and
    // starting one releases whatever is held, which on a bucket that was never stopped is nothing.
    response<string_body> EsmServer::handleSetBucketStopped(const request<string_body> &req, const bool stop) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", stop ? "stop-bucket" : "start-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, ern)) return *denied;

        auto &bus = Database::EventBus::instance();
        boost::json::object answer{{"ern", bucket->ern}, {"name", bucket->name}, {"stopped", stop}};

        if (stop) {
            // The flag before the hold: an event published in between is then held by the flag,
            // where the other order would leave it pending and delivered while the bucket was
            // already meant to be stopped.
            if (!bucket->stopped) {
                bucket->stopped = true;
                std::ignore = repo->upsertBucket(*bucket);
            }
            const auto held = bus.HoldDeliveries(bucket->ern);
            if (held < 0) {
                return ErrorResponse(req, status::internal_server_error,
                                     "Bucket stopped, but its waiting deliveries could not be held; try stop-bucket again");
            }
            answer["held"] = bus.CountHeld(bucket->ern);
            log_info << "ESM bucket stopped, bucket: " << bucket->name << ", deliveries held now: " << held;
        } else {
            // The other way round for the same reason: cleared first, so nothing published from here
            // on is held, then whatever was held is let go.
            if (bucket->stopped) {
                bucket->stopped = false;
                std::ignore = repo->upsertBucket(*bucket);
            }
            const auto released = bus.ReleaseHeld(bucket->ern);
            if (released < 0) {
                return ErrorResponse(req, status::internal_server_error,
                                     "Bucket started, but its held events could not all be released; try start-bucket again");
            }
            answer["released"] = released;
            log_info << "ESM bucket started, bucket: " << bucket->name << ", events released: " << released;
        }

        return JsonResponse(req, status::ok, boost::json::serialize(answer));
    }

    // Replaces a bucket's lifecycle rules - see Database::Entity::ESM::LifecycleRule - or, with
    // clear, removes them. Validated as a whole, so a bucket never ends up with half of a set.
    // Objects already archived stay archived either way: rules decide what to archive, not what
    // to bring back, and that is restore-object's.
    response<string_body> EsmServer::handleSetBucketLifecycle(const request<string_body> &req, const bool clear) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", clear ? "delete-bucket-lifecycle" : "set-bucket-lifecycle");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        std::vector<Database::Entity::ESM::LifecycleRule> rules;
        if (!clear) {
            const auto *entries = jv.as_object().if_contains("rules");
            if (entries == nullptr || !entries->is_array()) return ErrorResponse(req, status::bad_request, "rules is required, as an array");
            for (const auto &entry: entries->as_array()) {
                if (!entry.is_object()) return ErrorResponse(req, status::bad_request, "every rule has to be an object");
                Database::Entity::ESM::LifecycleRule rule;
                try {
                    rule.id = Core::GetStringValue(entry, "id");
                    rule.prefix = Core::GetStringValue(entry, "prefix");
                    rule.archiveAfterDays = Core::GetLongValue(entry, "archiveAfterDays");
                    rule.restoreDays = Core::GetLongValue(entry, "restoreDays");
                    rule.enabled = !entry.as_object().contains("enabled") || Core::GetBoolValue(entry, "enabled");
                } catch (const std::exception &) {
                    return ErrorResponse(req, status::bad_request, "a rule has a field of the wrong type");
                }
                if (const auto problem = Database::Entity::ESM::LifecycleRuleProblem(rule)) return ErrorResponse(req, status::bad_request, *problem);
                if (std::ranges::any_of(rules, [&rule](const auto &other) { return other.id == rule.id; })) {
                    return ErrorResponse(req, status::bad_request, "rule " + rule.id + " is given twice");
                }
                rules.push_back(rule);
            }
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, ern)) return *denied;
        // Euclid's own buckets - application artifacts, infrastructure declarations - are read
        // straight off the disk by the modules that use them, which know nothing of an archive.
        if (bucket->internal && !rules.empty()) {
            return ErrorResponse(req, status::conflict, "Internal buckets cannot have lifecycle rules");
        }

        bucket->lifecycleRules = rules;
        std::ignore = repo->upsertBucket(*bucket);
        log_info << "ESM bucket lifecycle " << (clear ? "removed" : "set") << ", bucket: " << bucket->name << ", rules: " << rules.size();

        boost::json::array out;
        for (const auto &rule: rules) out.push_back(lifecycleRuleToJson(rule));
        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", bucket->ern}, {"name", bucket->name}, {"rules", out}
                            }));
    }

    response<string_body> EsmServer::handleGetBucketLifecycle(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-bucket-lifecycle");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        if (ern.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        const auto bucket = Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(ern);
        if (!bucket.has_value()) return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, ern)) return *denied;

        boost::json::array out;
        for (const auto &rule: bucket->lifecycleRules) out.push_back(lifecycleRuleToJson(rule));
        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", bucket->ern}, {"name", bucket->name}, {"rules", out}
                            }));
    }

    // Archives or restores one object by hand - by ern, or by bucketErn and key. Archiving does
    // not need a rule: it is what an operator does to something they know is not wanted online.
    // Restoring takes an optional "days", the grace period, defaulting to the covering rule's.
    // Both are idempotent: an object already where it was asked to go is answered as it is.
    response<string_body> EsmServer::handleSetObjectArchived(const request<string_body> &req, const bool archive) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", archive ? "archive-object" : "restore-object");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto ern = Core::GetStringValue(jv, "ern");
        const auto bucketErn = Core::GetStringValue(jv, "bucketErn");
        const auto key = Core::GetStringValue(jv, "key");
        if (ern.empty() == (bucketErn.empty() || key.empty())) {
            return ErrorResponse(req, status::bad_request, "name the object either by ern, or by bucketErn and key");
        }
        long days = 0;
        try {
            days = Core::GetLongValue(jv, "days");
        } catch (const std::exception &) {
            return ErrorResponse(req, status::bad_request, "days has to be a number");
        }
        if (days < 0 || days > 36500) return ErrorResponse(req, status::bad_request, "days has to be from 1 to 36500");

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        if (!bucketErn.empty()) {
            if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;
        }
        const auto object = ern.empty() ? repo->findObjectByBucketAndKey(bucketErn, key) : repo->findObjectByErn(ern);
        if (!object.has_value()) {
            return ErrorResponse(req, status::not_found, ern.empty()
                                                             ? "Object not found, bucket: " + bucketErn + ", key: " + key
                                                             : "Object not found, ern: " + ern);
        }
        if (!ern.empty()) {
            if (const auto denied = denyUngrantedBucket(req, auth, object->bucketErn)) return *denied;
        }
        const auto bucket = repo->findBucketByErn(object->bucketErn);
        if (bucket.has_value() && bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }

        using Database::Entity::ESM::LifecycleState;
        const auto wanted = archive ? LifecycleState::ARCHIVED : LifecycleState::STANDARD;
        if (object->lifecycleState != wanted) {
            if (archive) {
                if (bucket.has_value() && bucket->internal) {
                    return ErrorResponse(req, status::conflict, "Objects of internal buckets cannot be archived");
                }
                if (!Database::Entity::ESM::IsDownloadable(object->status) || Database::Entity::ESM::IsDirectoryKey(object->key)) {
                    return ErrorResponse(req, status::conflict, "Only a complete object can be archived, status: " + Database::Entity::ESM::ObjectStatusToString(object->status));
                }
            }
            std::string error;
            if (archive && !bucket.has_value()) return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + object->bucketErn);
            const bool done = archive ? archiveObject(*object, *bucket, error) : restoreObject(*object, restoreDaysFor(*object, bucket, days), error);
            if (!done) return ErrorResponse(req, status::conflict, error);
        }

        const auto now = repo->findObjectByErn(object->ern);
        return JsonResponse(req, status::ok, boost::json::serialize(lifecycleOfObject(now.value_or(*object))));
    }

    response<string_body> EsmServer::handleRenameBucket(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "rename-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::RenameBucketRequest>(jv);
        if (request.ern.empty() || request.newName.empty()) {
            return ErrorResponse(req, status::bad_request, "ern and newName are required");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(request.ern);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.ern);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, request.ern)) return *denied;

        if (bucket->name == request.newName) {
            return ErrorResponse(req, status::bad_request, "The bucket already has that name");
        }
        // Refused rather than merged: two buckets cannot share a name, and an operator who meant
        // to move objects between them has copy-object and move-object for that.
        //
        // Checked in the renamed bucket's own account and namespace rather than the caller's,
        // because that is where the new name has to be free - it is the pair the new ERN is built
        // from a few lines below - and because a name taken in some other account says nothing
        // about whether this rename can go ahead.
        if (repo->findBucketByName(bucket->accountId, bucket->nameSpace, request.newName).has_value()) {
            return ErrorResponse(req, status::conflict, "Bucket already exists, name: " + request.newName);
        }

        // A transfer server names the bucket it serves, and its clients are mid-session; changing
        // the bucket underneath it would leave uploads going to an ERN that no longer exists.
        // Every server on the host: a transfer server serves a bucket by ERN, which is unique
        // installation-wide, so one in any account or namespace can be the one mid-session.
        for (const auto servers = Database::RepositoryFactory::instance().etsRepository()->listAllServers("");
             const auto &server: servers) {
            if (server.bucketErn == request.ern) {
                return ErrorResponse(req, status::conflict, "Bucket is served by transfer server '" + server.serverId + "'; stop it or point it at another bucket first");
            }
        }

        // A bucket an application's euclid/ folder declares is named there: EAP finds it by that
        // name and keeps track of it by its ERN. Renamed here, the next apply would create the old
        // bucket again, empty, and the ERN EAP holds would point at nothing.
        for (const auto &application: Database::RepositoryFactory::instance().eapRepository()->listAllApplications("")) {
            if (std::ranges::find(application.infrastructure, request.ern) != application.infrastructure.end()) {
                return ErrorResponse(req, status::conflict, "Bucket is declared by application " + application.applicationId +
                                                            "'s euclid/ folder; rename it there and apply the application");
            }
        }

        const auto oldErn = bucket->ern;
        const auto oldName = bucket->name;
        const auto newErn = Core::createEsmBucketErn(bucket->accountId, bucket->nameSpace, request.newName);

        // The bucket first: if anything below fails, the objects still point at a bucket that
        // exists under its new ERN, which is recoverable by running the rename again. The reverse
        // order would leave objects pointing at an ERN nothing answers to.
        const auto stored = repo->renameBucket(oldErn, request.newName, newErn);
        if (!stored.has_value()) {
            return ErrorResponse(req, status::internal_server_error, "Could not rename bucket, ern: " + oldErn);
        }

        const auto objects = repo->renameBucketObjects(oldErn, newErn, oldName, request.newName);

        // Subscriptions name the bucket they watch, and a subscription left on the old ERN would
        // simply stop delivering - silently, since nothing publishes under that ERN any more.
        // Both ways round: the topics this bucket's events go to, and the topics whose messages are
        // stored in it.
        const auto subscriptions = repo->repointSubscriptions(oldErn, newErn) +
                                   Database::RepositoryFactory::instance().ensRepository()->repointSubscriptionTargets(oldErn, newErn);

        // Everything outside ESM that names the bucket by ERN, the same way: an application's
        // artifact bucket and the resources it may use, the grants that enforce those, and the API
        // gateway's upload routes. Left on the old ERN, an application would fail to fetch its
        // artifact on its next start, lose access to the bucket if its access is restricted, and an
        // upload route would answer "bucket not found". The object ERNs move with the name, so a
        // grant on "...:object:<old>/reports/*" is rewritten too.
        const auto oldObjectPrefix = Core::createEsmObjectErn(bucket->accountId, bucket->nameSpace, oldName + "/");
        const auto newObjectPrefix = Core::createEsmObjectErn(bucket->accountId, bucket->nameSpace, request.newName + "/");
        const auto rewrite = [&](const std::string &resourceErn) -> std::optional<std::string> {
            if (resourceErn == oldErn) return newErn;
            if (resourceErn.starts_with(oldObjectPrefix)) return newObjectPrefix + resourceErn.substr(oldObjectPrefix.size());
            return std::nullopt;
        };
        long applications = 0, grants = 0, routes = 0;
        try {
            applications = Database::RepositoryFactory::instance().eapRepository()->repointApplicationResources(rewrite);
            grants = Database::RepositoryFactory::instance().eamRepository()->repointGrantResources(bucket->accountId, rewrite);
            const auto eag = Database::RepositoryFactory::instance().eagRepository();
            for (auto &route: eag->listAllRoutes("")) {
                if (route.upload.bucket != oldErn) continue;
                route.upload.bucket = newErn;
                std::ignore = eag->upsertRoute(route);
                ++routes;
            }
        } catch (const std::exception &e) {
            // The bucket and its objects are renamed by now. Running the same rename again finds
            // nothing left under the old name in ESM, so it is the references that need the hand:
            // said loudly, with what was done, rather than reported as a clean success.
            log_error << "ESM bucket renamed, but repointing the references to it failed, from: " << oldErn << ", to: " << newErn
                    << ", applications: " << applications << ", grants: " << grants << ", routes: " << routes << ", error: " << e.what();
            return ErrorResponse(req, status::internal_server_error,
                                 "Bucket renamed to " + request.newName + ", but updating the applications, grants and routes that name it failed: " + e.what());
        }

        log_info << "ESM bucket renamed, from: " << oldName << ", to: " << request.newName << ", objects: " << objects << ", subscriptions: " << subscriptions
                << ", applications: " << applications << ", grants: " << grants << ", routes: " << routes;

        Database::EventBus::instance().Publish(
            "esm.bucket.modified",
            boost::json::value{
                {"ern", stored->ern}, {"name", stored->name}, {"previousErn", oldErn},
                {"previousName", oldName}, {"accountId", stored->accountId}, {"region", stored->region}
            },
            "esm");

        Dto::ESM::RenameBucketResponse response;
        applyMetadata(response, *auth.user);
        response.name = stored->name;
        response.ern = stored->ern;
        response.objects = objects;
        response.subscriptions = subscriptions;
        response.applications = applications;
        response.grants = grants;
        response.routes = routes;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // What storeObject() came to: the object, or why there is none.
    struct StoredObject {
        Database::Entity::ESM::Object object;

        // The key held these bytes already, so nothing was written and nobody was told.
        bool unchanged = false;

        status failure = status::ok;
        std::string error;
    };

    // Stores a small object that is wholly in memory: the file, its row, the bucket's counters and
    // the event. Shared by put-object and by the topic messages a bucket is subscribed to, so that
    // encryption, versioning and notifications cannot differ between the two.
    //
    // @param object who it belongs to and its attributes; everything about the bytes is filled in.
    // @param userId who asked, for the event.
    static StoredObject storeObject(const Database::Entity::ESM::Bucket &bucket, const std::string &key, const std::string &data,
                                    Database::Entity::ESM::Object object, const std::string &userId) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto &bucketErn = bucket.ern;

        // Settled before anything is written: a bucket whose key cannot be used refuses the upload
        // rather than storing the object in the clear.
        const auto writeKey = writeKeyForBucket(bucket);
        if (!writeKey.error.empty()) {
            return {.failure = status::conflict, .error = writeKey.error};
        }

        // Looked up before writing so a re-upload to the same key can be recognized (and the file
        // it replaces cleaned up below), same as complete-upload's existingObject.
        const auto existingObject = repo->findObjectByBucketAndKey(bucketErn, key);
        const auto internalName = Core::UuidUtils::CreateRandomUuid();
        const auto ern = Core::createEsmObjectErn(object.accountId, bucket.nameSpace, bucket.name + "/" + key);

        // Small enough to hash/sniff inline rather than handing off to a background thread the way
        // complete-upload does for a potentially huge assembled file - this whole handler only
        // exists for objects under the client's part size in the first place.
        //
        // Taken from the bytes the client sent rather than read back off the file: identical for an
        // object stored in the clear, and for an encrypted one the only way to get a checksum and a
        // content type that describe the object instead of its ciphertext. And taken before
        // anything is written, because in a versioned bucket it decides whether anything is.
        const auto md5Sum = Core::CryptoUtils::md5Sum(data);
        const auto contentType = contentTypeForBuffer(data, key);

        // The bytes the key already holds: nothing to store, nothing to tell anybody about. The
        // answer describes what is there, so a client that wanted the object stored learns it is.
        const auto outcome = Database::Entity::ESM::DecideUploadOutcome(bucket.versioning, existingObject, md5Sum);
        if (outcome == Database::Entity::ESM::UploadOutcome::UNCHANGED) {
            log_info << "ESM put object unchanged, bucket: " << bucketErn << ", key: " << key << ", md5Sum: " << md5Sum;
            return {.object = *existingObject, .unchanged = true};
        }

        // The next of the configured storage directories, or the data directory - see StorageDirs.h.
        const auto storageDir = NextStorageDir(esmDataDir(), data.size());
        if (!storageDir.has_value()) {
            log_error << "ESM could not create any storage directory, bucket: " << bucketErn << ", key: " << key;
            return {.failure = status::internal_server_error, .error = "Could not store object"};
        }

        // Fanned out over two levels of its own name rather than written straight into the storage
        // directory - see Core::DirUtils, and the nine million entries that made it necessary.
        const std::filesystem::path destPath = Core::DirUtils::CreateFilePath(storageDir->root, internalName);
        try {
            std::ofstream dest(destPath, std::ios::binary | std::ios::trunc);
            if (!dest.is_open()) {
                // With the reason: a full disk, a directory the object storage has outgrown, a
                // permission that changed under the module and no file descriptors left all arrive
                // here as the same silent false, and they call for entirely different things.
                log_error << "ESM could not write object, bucket: " << bucketErn << ", key: " << key << ", path: " << destPath.string() << ", error: " << std::strerror(errno);
                return {.failure = status::internal_server_error, .error = "Could not write object"};
            }
            // The bytes go to disk exactly once, already encrypted if the bucket says so: there is
            // no moment at which the plaintext of an encrypted object exists as a file.
            if (writeKey.material.empty()) {
                dest.write(data.data(), static_cast<std::streamsize>(data.size()));
            } else {
                const auto encrypted = Core::ObjectCipher::Encrypt(writeKey.material, data);
                dest.write(encrypted.data(), static_cast<std::streamsize>(encrypted.size()));
            }

            // Closed here rather than by the destructor, and checked: a write that fails as the
            // last buffer reaches the kernel would otherwise be reported to the client as a
            // successful put, and the object would be recorded with a size the file does not have.
            dest.close();
            if (!dest.good()) {
                log_error << "ESM could not write object, bucket: " << bucketErn << ", key: " << key << ", path: " << destPath.string() << ", error: " << std::strerror(errno);
                discardPartialObject(destPath);
                return {.failure = status::internal_server_error, .error = "Could not write object"};
            }
        } catch (const std::exception &ex) {
            log_error << "ESM could not write object, bucket: " << bucketErn << ", key: " << key << ", error: " << ex.what();
            discardPartialObject(destPath);
            return {.failure = status::internal_server_error, .error = "Could not write object"};
        }
        if (!persistObjectFile(destPath, "bucket: " + bucketErn + ", key: " + key)) {
            discardPartialObject(destPath);
            return {.failure = status::internal_server_error, .error = "Could not write object"};
        }

        // The object being replaced, kept before the row that names its file is overwritten: from
        // then on this is the only record of where that file is.
        if (outcome == Database::Entity::ESM::UploadOutcome::NEW_VERSION) {
            try {
                repo->insertObjectVersion(Database::Entity::ESM::SupersededVersion(*existingObject));
            } catch (const std::exception &ex) {
                log_error << "ESM could not keep the previous version, bucket: " << bucketErn << ", key: " << key << ", error: " << ex.what();
                discardPartialObject(destPath);
                return {.failure = status::internal_server_error, .error = "Could not keep the previous version"};
            }
        }

        if (existingObject) object.oid = existingObject->oid;
        object.bucketErn = bucketErn;
        object.key = key;
        object.internalName = internalName;
        object.internalDir = storageDir->internalDir;
        object.ern = ern;
        object.size = static_cast<long>(data.size());
        object.status = Database::Entity::ESM::ObjectStatus::COMPLETED;
        object.contentType = contentType;
        object.md5Sum = md5Sum;
        object.encryptionKeyErn = bucket.encryptionKeyErn;
        if (bucket.versioning) object.versionId = Database::Entity::ESM::NewVersionId();
        // Writing it is using it.
        object.lastAccessed = std::chrono::system_clock::now();
        repo->upsertObject(object);
        // New bytes are online whatever the key's old ones were - see clearObjectLifecycle().
        std::ignore = repo->clearObjectLifecycle(object);

        // A directory is not one of the bucket's objects as far as its counters are concerned -
        // it holds no bytes and is not something a client stored, so counting it as one would
        // report a bucket as fuller than what a listing shows. It gets its own counter instead.
        //
        // Counted only when the key is new. Writing over an existing key replaces one object with
        // another; it does not add one, and the bytes that arrive replace the bytes that were
        // there rather than piling on top of them. Both were added unconditionally, so every
        // re-upload left a phantom object and a second copy of its size behind - measured by
        // uploading 6 bytes and then 12 to one key, which read as 2 objects of 18 bytes.
        const bool isDirectory = Database::Entity::ESM::IsDirectoryKey(key);
        const long previousSize = existingObject ? existingObject->size : 0;
        repo->adjustBucketCounters(bucketErn, object.size - previousSize,
                                   isDirectory || existingObject ? 0 : 1,
                                   isDirectory && !existingObject ? 1 : 0);

        // A re-upload to the same key replaces the DB row above; drop the now-unreferenced old file -
        // unless it was kept as a version, whose row still names it.
        if (outcome == Database::Entity::ESM::UploadOutcome::REPLACE && existingObject && !existingObject->internalName.empty() &&
            existingObject->internalName != internalName) {
            removeObjectFile(*existingObject);
        }
        if (outcome == Database::Entity::ESM::UploadOutcome::NEW_VERSION) pruneVersions(bucket, ern);

        log_info << "ESM put object, bucket: " << bucketErn << ", key: " << key << ", internalName: " << internalName << ", size: " << data.size();

        // Uploading to a key that already held an object replaces it, which is an update of that
        // key rather than a second creation of it - a listener that treats "created" as "this key
        // is new" should not be told twice.
        publishObjectEvent(existingObject ? kObjectUpdated : kObjectCreated, object, bucket, userId);

        return {.object = object};
    }

    response<string_body> EsmServer::handlePutObject(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "put-object");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        const auto bucketErn = bucketErnHeader(req);
        if (bucketErn.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-bucket-ern header");
        }
        const auto key = std::string(req["x-euclid-key"]);
        if (key.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-key header");
        }
        const auto attributes = attributesFromHeader(req);

        // Euclid's own, sent separately so they cannot be confused with the caller's and are not
        // returned by list-object-attributes. This is where a producer says what the next hop has
        // to know but the bucket cannot express - how urgent the work is, most of all.
        const auto systemAttributes = attributesFromHeader(req, "x-euclid-system-attributes");
        if (!systemAttributes.has_value()) {
            return ErrorResponse(req, status::bad_request, "Malformed x-euclid-system-attributes header");
        }
        if (!attributes.has_value()) {
            return ErrorResponse(req, status::bad_request, "Malformed x-euclid-attributes header");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucketErn);
        }
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        Database::Entity::ESM::Object object;
        object.owner = auth.user->userId;
        object.region = auth.user->region;
        object.accountId = auth.user->accountId;
        object.nameSpace = std::string(req["x-euclid-namespace"]);
        object.attributes = *attributes;
        object.systemAttributes = *systemAttributes;

        const auto stored = storeObject(*bucket, key, req.body(), std::move(object), auth.user->userId);
        if (!stored.error.empty()) return ErrorResponse(req, stored.failure, stored.error);

        Dto::ESM::CompleteUploadResponse response;
        applyMetadata(response, *auth.user);
        response.bucketErn = bucketErn;
        response.key = key;
        response.ern = stored.object.ern;
        response.size = stored.object.size;
        response.status = Database::Entity::ESM::ObjectStatusToString(stored.object.status);
        response.contentType = stored.object.contentType;
        response.md5Sum = stored.object.md5Sum;
        response.versionId = stored.object.versionId;
        response.unchanged = stored.unchanged;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // ── EventBus ─────────────────────────────────────────────────────────────
    // Consumer side of ENS's ESM-type topic subscriptions: a message published to a topic becomes
    // an object in the subscribed bucket. ENS chose the key, from the message's id, so an event
    // delivered twice - the bus promises at least once - and a resent message both find the object
    // already there instead of adding another.
    static bool handleTopicMessageDelivery(const Database::EventEnvelope &envelope) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto key = Core::GetStringValue(envelope.payload, "key");
        const auto body = Core::GetStringValue(envelope.payload, "body");
        if (key.empty()) {
            log_error << "ESM topic message delivery without a key, sourceErn: " << envelope.sourceErn << ", messageId: " << envelope.messageId;
            return true;// ack - it will not have one next time either
        }

        auto bucket = repo->findBucketByErn(envelope.targetErn);
        if (!bucket.has_value()) {
            // Renamed since the message was published: the subscription has followed the bucket, and
            // the event still carries the old name.
            const auto subscriptionErn = Core::GetStringValue(envelope.payload, "subscriptionErn");
            for (const auto &subscription: Database::RepositoryFactory::instance().ensRepository()->listSubscriptionsBySourceErn(envelope.sourceErn)) {
                if (subscription.ern == subscriptionErn && subscription.targetErn != envelope.targetErn) bucket = repo->findBucketByErn(subscription.targetErn);
            }
        }
        if (!bucket.has_value()) {
            log_warning << "ESM topic message not stored, target bucket not found, ern: " << envelope.targetErn << ", sourceErn: " << envelope.sourceErn
                        << ", messageId: " << envelope.messageId;
            return true;// ack - the bucket is gone, nothing to retry
        }

        // Compared here rather than left to storeObject(), which only treats the same bytes as
        // unchanged in a versioned bucket.
        if (const auto existing = repo->findObjectByBucketAndKey(bucket->ern, key);
            existing.has_value() && existing->md5Sum == Core::CryptoUtils::md5Sum(body)) {
            log_debug << "ESM topic message already stored, bucket: " << bucket->ern << ", key: " << key;
            return true;
        }

        const auto readAttributes = [&envelope](const char *field) {
            std::map<std::string, Database::Entity::COM::Variant> out;
            if (!envelope.payload.is_object()) return out;
            const auto *value = envelope.payload.as_object().if_contains(field);
            if (value == nullptr || !value->is_object()) return out;
            for (const auto &attribute: value->as_object()) {
                // One at a time: one that cannot be read must not cost the message.
                try {
                    out[attribute.key()] = Dto::ESM::EsmMapper::toEntity(boost::json::value_to<Dto::COM::Variant>(attribute.value()));
                } catch (const std::exception &e) {
                    log_warning << "ESM topic message delivery: dropping unreadable " << field << " entry, name: " << attribute.key()
                                << ", error: " << e.what();
                }
            }
            return out;
        };

        Database::Entity::ESM::Object object;
        object.owner = Core::GetStringValue(envelope.payload, "owner");
        object.region = bucket->region;
        object.accountId = bucket->accountId;
        object.nameSpace = bucket->nameSpace;
        object.attributes = readAttributes("attributes");
        object.systemAttributes = readAttributes("systemAttributes");
        const auto owner = object.owner;

        const auto stored = storeObject(*bucket, key, body, std::move(object), owner);
        if (!stored.error.empty()) {
            log_error << "ESM topic message not stored, bucket: " << bucket->ern << ", key: " << key << ", messageId: " << envelope.messageId
                      << ", error: " << stored.error;
            return false;// tried again
        }
        return true;
    }

    // Starts a multipart upload: stages a scratch storage on disk that the "upload-part" action
    // will later copy each part into, keyed by an upload ID the caller carries for the lifetime of
    // the upload. Internal to the create-upload/upload-part/complete-upload workflow used by the
    // CLI/Java client, rather than a bucket-management action in its own right.
    response<string_body> EsmServer::handleCreateUpload(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-upload");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CreateUploadRequest>(jv);

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(request.bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.bucketErn);
        }
        if (const auto denied = denyUngrantedBucket(req, auth, request.bucketErn)) return *denied;

        // Seeds the object row with status CREATED right away, so its lifecycle is observable
        // from the very start of the upload rather than only appearing once complete-upload
        // finishes. upload-part/complete-upload advance status via the same bucketErn+key key.
        // Starts from any existing object at this key (a re-upload) rather than a blank one, so
        // its internalName/ern/size - and thus the still-valid previous file on disk - survive
        // until complete-upload actually replaces them.
        //
        // A re-upload keeps the existing status, and that is the whole point of keeping the rest
        // of the row: handleGetObject serves nothing that is not COMPLETED, so stamping CREATED
        // over a finished object takes the previous version away from every reader the moment
        // somebody starts writing the next one - the file is still on disk, still correct, still
        // named by internalName, and answered with 409. Preserving internalName while resetting
        // the status preserved it for nobody.
        //
        // An abandoned re-upload made that permanent: the splitter re-uploaded keys it had
        // already published, was stopped mid-upload, and left 21 objects that had completed days
        // earlier unreadable for good. Every one of them still carried its md5Sum and
        // internalName, which is what proved they had been readable before the upload that
        // blinded them.
        //
        // The upload's own progress is not lost by this - it lives in the upload directory, which
        // is what upload-part and complete-upload actually work from. Only a first upload has no
        // previous version to protect, and there CREATED is right: there is nothing to read yet.
        Database::Entity::ESM::Object object;
        const auto existing = repo->findObjectByBucketAndKey(request.bucketErn, request.key);
        if (existing.has_value()) {
            object = *existing;
        }
        object.bucketErn = request.bucketErn;
        object.key = request.key;
        // The object collection carries a non-sparse unique index on "ern", so a row seeded without
        // one holds ern:"" - and any second upload created while the first is still CREATED collides
        // on that empty value with a duplicate-key error, which surfaces as a 500 on create-upload.
        // Assigning the ERN here (same derivation complete-upload uses) keeps every in-flight upload
        // distinct under the index. Only filled when empty, so a re-upload keeps the ERN its still
        // valid previous version was published under until complete-upload replaces it.
        if (object.ern.empty()) {
            object.ern = Core::createEsmObjectErn(auth.user->accountId, bucket->nameSpace, bucket->name + "/" + request.key);
        }
        object.owner = auth.user->userId;
        object.region = auth.user->region;
        object.accountId = auth.user->accountId;
        object.nameSpace = std::string(req["x-euclid-namespace"]);
        object.status = Database::Entity::ESM::StatusForCreatedUpload(existing.transform([](const auto &found) { return found.status; }));
        repo->upsertObject(object);

        const auto uploadId = Core::UuidUtils::CreateRandomUuid();
        const auto uploadDir = uploadDirFor(uploadId);

        std::error_code ec;
        std::filesystem::create_directories(uploadDir, ec);
        if (ec) {
            log_error << "ESM could not create upload, path: " << uploadDir.string() << ", error: " << ec.message();
            return ErrorResponse(req, status::internal_server_error, "Could not create upload storage");
        }

        // Records the upload's target bucket/key alongside the staged parts, so "complete-upload"
        // can assemble them into the right place using only the upload ID the client carries.
        // "replaces" is recorded here because complete-upload cannot work it out for itself: the
        // row seeded above means it always finds an object at this key, whether or not one was
        // there before the upload started - and the difference is exactly what decides whether it
        // publishes a created or an updated event.
        const boost::json::value meta = {
            {"bucketErn", request.bucketErn},
            {"key", request.key},
            {"owner", auth.user->userId},
            {"replaces", existing.has_value()},
            {"created", Core::DateTimeUtils::ToISO8601(std::chrono::system_clock::now())},
        };
        std::ofstream metaFile(uploadDir / kUploadMetaFile);
        metaFile << boost::json::serialize(meta);
        metaFile.close();

        log_info << "ESM upload created, id: " << uploadId << ", path: " << uploadDir.string();

        Dto::ESM::CreateUploadResponse response;
        applyMetadata(response, *auth.user);
        response.uploadId = uploadId;
        response.bucketErn = request.bucketErn;
        response.key = request.key;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Stores one part of an in-progress multipart upload. Internal to the create-upload/
    // upload-part/complete-upload workflow; the CLI's user-facing "upload-file" action is the only
    // caller for the CLI, splitting a local file into parts and calling this once per part.
    //
    // This handler does NOT conform to the JSON in/out convention every other action here uses:
    // uploadId/partNumber travel as "x-euclid-upload-id"/"x-euclid-part-number" headers instead of
    // JSON fields, and the request body is the part's raw bytes ("application/octet-stream")
    // rather than base64 wrapped in JSON. Parts are typically the bulk of an upload's bytes and
    // this action is never called by anything outside the CLI/Java client, so there's no external
    // consumer relying on a JSON schema here - skipping base64 (~33% smaller payload, no
    // encode/decode pass) is a straightforward win for large-file upload throughput.
    response<string_body> EsmServer::handleUploadPart(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "upload-part");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        const auto uploadId = std::string(req["x-euclid-upload-id"]);
        if (uploadId.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-upload-id header");
        }
        if (!IsTransferId(uploadId)) {
            return ErrorResponse(req, status::bad_request, "Invalid upload id: " + uploadId);
        }

        long partNumber = 0;
        try {
            partNumber = std::stol(std::string(req["x-euclid-part-number"]));
        } catch (const std::exception &) {
            return ErrorResponse(req, status::bad_request, "Missing or invalid x-euclid-part-number header");
        }

        const auto uploadDir = uploadDirFor(uploadId);
        if (!std::filesystem::exists(uploadDir / kUploadMetaFile)) {
            return ErrorResponse(req, status::not_found, "Upload not found, id: " + uploadId);
        }

        // Advances the object's status from CREATED to UPLOADING on the first part received.
        // Guarded on the current status so only the first of what can be thousands of parts on a
        // large upload triggers a write; every part still pays one indexed lookup, since the
        // bucketErn/key needed to find the object row live only in the upload's meta file.
        //
        // The guard also means a re-upload never moves: create-upload left the previous version
        // COMPLETED so readers keep getting it, and that has to hold for the whole upload, not
        // just until its first part lands.
        {
            std::ifstream metaFile(uploadDir / kUploadMetaFile);
            std::ostringstream buffer;
            buffer << metaFile.rdbuf();
            const auto meta = boost::json::parse(buffer.str());
            const auto bucketErn = std::string(meta.at("bucketErn").as_string());
            const auto key = std::string(meta.at("key").as_string());

            const auto repo = Database::RepositoryFactory::instance().esmRepository();
            if (auto object = repo->findObjectByBucketAndKey(bucketErn, key);
                object.has_value() && object->status == Database::Entity::ESM::ObjectStatus::CREATED) {
                object->status = Database::Entity::ESM::ObjectStatus::UPLOADING;
                repo->upsertObject(*object);
            }
        }

        const auto &data = req.body();

        std::ofstream partFile(uploadDir / partFileName(partNumber), std::ios::binary | std::ios::trunc);
        if (!partFile.is_open()) {
            return ErrorResponse(req, status::internal_server_error, "Could not write upload part");
        }
        partFile.write(data.data(), static_cast<std::streamsize>(data.size()));
        partFile.close();

        log_debug << "ESM upload part, id: " << uploadId << ", part: " << partNumber << ", size: " << data.size();

        Dto::ESM::UploadPartResponse response;
        applyMetadata(response, *auth.user);
        response.uploadId = uploadId;
        response.partNumber = partNumber;
        response.size = static_cast<long>(data.size());

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Assembles a completed multipart upload's staged parts into the final object under the
    // bucket's storage storage, then discards the upload's scratch storage. Internal to the
    // create-upload/upload-part/complete-upload workflow; called by the CLI's "upload-file" action
    // once all parts have been uploaded.
    // Throws away a multipart upload that will not be finished: the staged parts, and - for a
    // first upload - the object row create-upload seeded for bytes that never arrived. The
    // counterpart complete-upload has always needed, and without which an interrupted upload left
    // scratch storage under an id nothing would ever complete.
    response<string_body> EsmServer::handleAbortUpload(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "abort-upload");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::AbortUploadRequest>(jv);
        if (request.uploadId.empty()) {
            return ErrorResponse(req, status::bad_request, "uploadId is required");
        }
        if (!IsTransferId(request.uploadId)) {
            return ErrorResponse(req, status::bad_request, "Invalid upload id: " + request.uploadId);
        }

        const auto uploadDir = uploadDirFor(request.uploadId);
        const auto metaPath = uploadDir / kUploadMetaFile;
        if (!std::filesystem::exists(metaPath)) {
            // Also what a completed upload answers, since complete-upload takes the directory with
            // it - and "there is no such upload" is the truth in both cases.
            return ErrorResponse(req, status::not_found, "Upload not found, id: " + request.uploadId);
        }

        boost::json::value meta;
        {
            std::ifstream metaFile(metaPath);
            std::ostringstream buffer;
            buffer << metaFile.rdbuf();
            meta = boost::json::parse(buffer.str());
        }
        const auto bucketErn = std::string(meta.at("bucketErn").as_string());
        const auto key = std::string(meta.at("key").as_string());
        const auto *replacesValue = meta.is_object() ? meta.as_object().if_contains("replaces") : nullptr;
        const auto replaces = replacesValue != nullptr && replacesValue->is_bool() && replacesValue->as_bool();

        // The same grant complete-upload needs. Discarding somebody else's upload is not a
        // read-only mistake: for a first upload it deletes the row they were writing.
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        // A first upload's row describes an object whose bytes never arrived, so it goes with the
        // upload. A re-upload's row is the previous version - still published, still readable,
        // still named by an internalName that points at a file on disk - and deleting it would do
        // exactly the damage create-upload goes to such lengths to avoid. See the comment there
        // about the 21 objects an abandoned re-upload once blinded for good.
        auto objectRemoved = false;
        {
            const auto object = repo->findObjectByBucketAndKey(bucketErn, key);
            if (Database::Entity::ESM::RemoveObjectOnAbandonedUpload(
                replaces, object.transform([](const auto &found) { return found.status; }))) {
                repo->deleteObjectByErn(object->ern);
                objectRemoved = true;
            }
        }

        // Counted before the directory goes, for the answer. Nothing else depends on it, so a
        // directory that cannot be read is reported as zero parts rather than failing the abort.
        long parts = 0;
        std::error_code countError;
        for (const auto &entry: std::filesystem::directory_iterator(uploadDir, countError)) {
            if (entry.path().filename() != kUploadMetaFile) ++parts;
        }

        std::error_code removeError;
        std::filesystem::remove_all(uploadDir, removeError);
        if (removeError) {
            // The row is already gone at this point, so saying the abort failed would be worse
            // than saying it worked: a caller who retried would get a 404 and be none the wiser
            // about the directory that is actually still there.
            log_error << "ESM could not remove upload storage, id: " << request.uploadId
                    << ", path: " << uploadDir.string() << ", error: " << removeError.message();
        }

        log_info << "ESM upload aborted, id: " << request.uploadId << ", key: " << key
                << ", parts: " << parts << ", object removed: " << (objectRemoved ? "yes" : "no");

        // No counter adjustment: an upload that never completed was never counted. Only
        // complete-upload and put-object call adjustBucketCounters(), and neither ran.
        Dto::ESM::AbortUploadResponse response;
        applyMetadata(response, *auth.user);
        response.uploadId = request.uploadId;
        response.bucketErn = bucketErn;
        response.key = key;
        response.parts = parts;
        response.objectRemoved = objectRemoved;

        return JsonResponse(req, status::ok, response.toJson());
    }

    response<string_body> EsmServer::handleCompleteUpload(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "complete-upload");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CompleteUploadRequest>(jv);
        log_info << "ESM CompleteUpload, id: " << request.uploadId;

        // Same headers put-object takes: an upload big enough to be split into parts must not lose
        // the metadata a small one keeps - and the system attributes least of all, since a large
        // file is exactly the one whose priority somebody bothered to decide.
        const auto attributes = attributesFromHeader(req);
        if (!attributes.has_value()) {
            return ErrorResponse(req, status::bad_request, "Malformed x-euclid-attributes header");
        }
        const auto systemAttributes = attributesFromHeader(req, "x-euclid-system-attributes");
        if (!systemAttributes.has_value()) {
            return ErrorResponse(req, status::bad_request, "Malformed x-euclid-system-attributes header");
        }

        if (!IsTransferId(request.uploadId)) {
            return ErrorResponse(req, status::bad_request, "Invalid upload id: " + request.uploadId);
        }
        const auto uploadDir = uploadDirFor(request.uploadId);
        const auto metaPath = uploadDir / kUploadMetaFile;
        if (!std::filesystem::exists(metaPath)) {
            return ErrorResponse(req, status::not_found, "Upload not found, id: " + request.uploadId);
        }

        boost::json::value meta;
        {
            std::ifstream metaFile(metaPath);
            std::ostringstream buffer;
            buffer << metaFile.rdbuf();
            meta = boost::json::parse(buffer.str());
        }
        const auto bucketErn = std::string(meta.at("bucketErn").as_string());
        const auto key = std::string(meta.at("key").as_string());
        // Written by create-upload; absent from an upload started by an older ESM, in which case
        // the object counts as new - which is what it is in all but the overwrite case.
        const auto *replacesValue = meta.is_object() ? meta.as_object().if_contains("replaces") : nullptr;
        const auto replaces = replacesValue != nullptr && replacesValue->is_bool() && replacesValue->as_bool();

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        const auto bucket = repo->findBucketByErn(bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucketErn);
        }
        // Checked here rather than at create-upload only: the upload's parts are already staged,
        // but nothing has been written into the bucket yet, and this is the call that would.
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        // Resolved here rather than in the background pass below, so a bucket whose key cannot be
        // used is reported as a failed completion the caller can act on, instead of leaving the
        // object stuck at UPLOADED with the reason only in the log.
        const auto writeKey = writeKeyForBucket(*bucket);
        if (!writeKey.error.empty()) {
            return ErrorResponse(req, status::conflict, writeKey.error);
        }

        // Zero-padded part filenames sort lexicographically in numeric order.
        std::vector<std::filesystem::path> parts;
        for (const auto &entry: std::filesystem::directory_iterator(uploadDir)) {
            if (entry.path().filename().string().starts_with("part-")) {
                parts.push_back(entry.path());
            }
        }
        std::ranges::sort(parts);

        if (parts.empty()) {
            return ErrorResponse(req, status::bad_request, "Upload has no parts, id: " + request.uploadId);
        }

        // Objects live in a flat storage named after a freshly generated UUID rather than
        // under a bucket/key path - the database (looked up below by bucketErn+key) is the only
        // place that mapping is recorded, so a bare storage listing can't be used to browse or
        // resolve objects by key.
        const auto existingObject = repo->findObjectByBucketAndKey(bucketErn, key);
        const auto internalName = Core::UuidUtils::CreateRandomUuid();
        const auto ern = Core::createEsmObjectErn(auth.user->accountId, bucket->nameSpace, bucket->name + "/" + key);

        // Cheap (stat-only, no reads) so it can be reported in the response below without waiting
        // for the background pass to actually assemble the file.
        std::size_t totalSize = 0;
        for (const auto &partPath: parts) totalSize += std::filesystem::file_size(partPath);

        // Chosen here, where the assembled size is known, so a filesystem without room for it is
        // passed over - see StorageDirs.h. Before the row is touched below, so a refusal here
        // leaves a re-uploaded key readable as it was.
        const auto storageDir = NextStorageDir(esmDataDir(), totalSize);
        if (!storageDir.has_value()) {
            log_error << "ESM could not create any storage directory, upload id: " << request.uploadId;
            return ErrorResponse(req, status::internal_server_error, "Could not store object");
        }

        // All parts are in (that's what calling complete-upload means) but post-processing -
        // assembly, MD5, content-type detection - hasn't run yet. Marking UPLOADED now and
        // returning immediately makes that in-between window observable instead of blocking the
        // caller (and the gateway worker thread handling them) for as long as a potentially huge
        // file takes to assemble and hash; a background thread below does that work and advances
        // the object to COMPLETED once it's actually done.
        if (existingObject) {
            Database::Entity::ESM::Object uploaded = *existingObject;
            uploaded.status = Database::Entity::ESM::ObjectStatus::UPLOADED;
            repo->upsertObject(uploaded);
        }

        const auto owner = auth.user->userId;
        const auto region = auth.user->region;
        const auto accountId = auth.user->accountId;
        const auto ns = std::string(req["x-euclid-namespace"]);

        // Detached rather than joined: Dispatch() must return promptly so the gateway worker
        // thread handling this request isn't tied up for as long as a multi-GB file takes to
        // assemble and hash. Everything it touches is captured by value (paths, strings, the
        // existingObject snapshot) since req and the variables above go out of scope once this
        // handler returns. The whole body is wrapped in try/catch: an exception escaping a
        // detached thread's entry function calls std::terminate() and takes down the entire
        // process, unlike an exception in a normal request handler which route()/Dispatch() would
        // otherwise catch.
        std::thread(
            [repo, uploadDir, parts, storageDir = *storageDir, internalName, ern, bucketErn, bucket, key, owner, region, accountId, ns, existingObject, replaces, attributes = *attributes, systemAttributes = *systemAttributes, encryptionKeyErn = bucket->
                encryptionKeyErn, keyMaterial = writeKey.material, uploadId = request.uploadId] {

                // Declared out here so the handlers below can discard a half-written file: it is
                // assigned as soon as the storage directory is known to exist, and an empty path means
                // nothing was created yet.
                std::filesystem::path destPath;
                try {
                    std::error_code ec;

                    // Fanned out over two levels of its own name rather than written straight into the
                    // storage directory - see Core::DirUtils. NextStorageDir() created the directory.
                    destPath = Core::DirUtils::CreateFilePath(storageDir.root, internalName);

                    std::size_t assembledSize = 0;
                    std::string md5Sum;
                    std::string contentType;

                    if (keyMaterial.empty()) {
                        {
                            std::ofstream dest(destPath, std::ios::binary | std::ios::trunc);
                            if (!dest.is_open()) {
                                // With the reason, because there is no telling these apart afterwards
                                // and they call for entirely different things: a full disk, a
                                // directory the object storage has outgrown, a permission that changed
                                // under the module, or no file descriptors left.
                                log_error << "Could not write object, upload id: " << uploadId << ", path: " << destPath.string()
                                        << ", error: " << std::strerror(errno);
                                return;
                            }

                            // Copied explicitly rather than with "dest << part.rdbuf()", which reports
                            // nothing and loses data twice over: inserting a streambuf that yields no
                            // characters sets failbit, so a single empty part silently discarded every
                            // part after it, and a write that failed halfway through was never noticed
                            // at all - the size recorded below came from stat'ing the parts rather
                            // than from what reached the disk. Either way the object was marked
                            // COMPLETED with contents that were not what had been uploaded, which is
                            // the one outcome a storage module must not produce.
                            std::string buffer(kAssemblyBufferSize, '\0');
                            for (const auto &partPath: parts) {
                                std::ifstream part(partPath, std::ios::binary);
                                if (!part.is_open()) {
                                    log_error << "Could not read upload part, upload id: " << uploadId << ", part: " << partPath.string()
                                            << ", error: " << std::strerror(errno);
                                    discardPartialObject(destPath);
                                    return;
                                }
                                while (part.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || part.gcount() > 0) {
                                    if (!dest.write(buffer.data(), part.gcount())) {
                                        log_error << "Could not write object, upload id: " << uploadId << ", path: " << destPath.string()
                                                << ", written: " << assembledSize << ", error: " << std::strerror(errno);
                                        discardPartialObject(destPath);
                                        return;
                                    }
                                    assembledSize += static_cast<std::size_t>(part.gcount());
                                }
                            }

                            // Closed explicitly and checked, rather than left to the destructor: a
                            // write only fails when the last buffer is handed to the kernel often
                            // enough - a full disk is exactly that case - and a destructor has nowhere
                            // to report it.
                            dest.close();
                            if (!dest.good()) {
                                log_error << "Could not write object, upload id: " << uploadId << ", path: " << destPath.string()
                                        << ", error: " << std::strerror(errno);
                                discardPartialObject(destPath);
                                return;
                            }
                        }

                        // Post-processing: MD5 the assembled file and sniff its content type from its
                        // first bytes before marking the object COMPLETED.
                        md5Sum = Core::CryptoUtils::md5SumFile(destPath.string());
                        contentType = contentTypeForFile(destPath, key);

                    } else {
                        // The same assembly, except that the assembled object is encrypted as it is
                        // written - so it is never on disk in the clear, not even for the moment it
                        // would take to encrypt a finished plaintext file afterwards. That rules out
                        // reading the result back to hash and sniff it, since what is there is
                        // ciphertext; both are taken from the plaintext as it streams past instead,
                        // which is also one pass over the parts rather than three.
                        Core::ObjectEncryptor encryptor(keyMaterial, destPath);
                        Core::Md5Digest digest;
                        std::string sniff;

                        std::string buffer(kAssemblyBufferSize, '\0');
                        for (const auto &partPath: parts) {
                            std::ifstream part(partPath, std::ios::binary);
                            while (part.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || part.gcount() > 0) {
                                const std::string_view chunk(buffer.data(), static_cast<std::size_t>(part.gcount()));
                                encryptor.write(chunk);
                                digest.update(chunk);
                                if (sniff.size() < kContentTypeSniffBytes) {
                                    sniff.append(chunk.substr(0, kContentTypeSniffBytes - sniff.size()));
                                }
                            }
                        }

                        assembledSize = static_cast<std::size_t>(encryptor.finish());
                        md5Sum = digest.hex();
                        contentType = contentTypeForBuffer(sniff, key);
                    }

                    // Decided now that the MD5 is known. The bytes the key already holds are not stored a
                    // second time: the assembled file goes, the upload's scratch storage with it, and the
                    // current object is put back the way it was before complete-upload marked it
                    // UPLOADED - what a client polling for COMPLETED is waiting to see.
                    const auto outcome = Database::Entity::ESM::DecideUploadOutcome(bucket.has_value() && bucket->versioning, existingObject, md5Sum);
                    if (outcome == Database::Entity::ESM::UploadOutcome::UNCHANGED) {
                        discardPartialObject(destPath);
                        std::filesystem::remove_all(uploadDir, ec);
                        if (ec)
                            log_warning << "Could not remove upload storage, path: " << uploadDir.string() << ", error: " << ec.message();
                        if (auto current = repo->findObjectByBucketAndKey(bucketErn, key);
                            current.has_value() && current->internalName == existingObject->internalName) {
                            current->status = existingObject->status;
                            repo->upsertObject(*current);
                        }
                        log_info << "Completed upload unchanged, id: " << uploadId << ", key: " << key << ", md5Sum: " << md5Sum;
                        return;
                    }

                    // On disk before the parts go and before the row says COMPLETED: after this the parts
                    // are the only other copy, and after the row nothing would ever look again.
                    if (!persistObjectFile(destPath, "upload id: " + uploadId)) {
                        discardPartialObject(destPath);
                        return;
                    }

                    // The object being replaced, kept before the row naming its file is overwritten. The
                    // snapshot is the one taken before complete-upload marked it UPLOADED, so the version
                    // is kept as what it was: COMPLETED. Before the parts go, so a failure here leaves
                    // the upload where a retry can find it.
                    if (outcome == Database::Entity::ESM::UploadOutcome::NEW_VERSION) {
                        repo->insertObjectVersion(Database::Entity::ESM::SupersededVersion(*existingObject));
                    }

                    std::filesystem::remove_all(uploadDir, ec);
                    if (ec)
                        log_warning << "Could not remove upload storage, path: " << uploadDir.string() << ", error: " << ec.message();

                    Database::Entity::ESM::Object object;
                    if (existingObject) object.oid = existingObject->oid;
                    object.bucketErn = bucketErn;
                    object.key = key;
                    object.internalName = internalName;
                    object.internalDir = storageDir.internalDir;
                    object.ern = ern;
                    object.owner = owner;
                    object.region = region;
                    object.accountId = accountId;
                    object.nameSpace = ns;
                    object.size = static_cast<long>(assembledSize);
                    object.status = Database::Entity::ESM::ObjectStatus::COMPLETED;
                    object.contentType = contentType;
                    object.md5Sum = md5Sum;
                    object.encryptionKeyErn = encryptionKeyErn;
                    if (bucket.has_value() && bucket->versioning) object.versionId = Database::Entity::ESM::NewVersionId();

                    // Merged onto whatever the row carries now, rather than assigned over it. This
                    // pass runs in the background after complete-upload has already answered, so a
                    // client that adds an attribute the moment its upload returns writes it to a row
                    // this would otherwise replace - the attribute is accepted, stored, and then
                    // silently lost. Re-reading here is the same reason the bucket is re-fetched
                    // below: the snapshot taken before assembly may be stale by now. The upload's own
                    // attributes still win on a conflict, since they are what this upload was told to
                    // store.
                    if (const auto current = repo->findObjectByBucketAndKey(bucketErn, key); current.has_value()) {
                        object.attributes = current->attributes;
                        object.systemAttributes = current->systemAttributes;
                    }
                    for (const auto &[name, value]: attributes) {
                        object.attributes[name] = value;
                    }
                    for (const auto &[name, value]: systemAttributes) {
                        object.systemAttributes[name] = value;
                    }
                    // Set when the upload is complete, not when it began: until now there was nothing
                    // anybody could use.
                    object.lastAccessed = std::chrono::system_clock::now();
                    repo->upsertObject(object);
                    // New bytes are online whatever the key's old ones were - see clearObjectLifecycle().
                    std::ignore = repo->clearObjectLifecycle(object);

                    // No snapshot to go stale: post-processing can take a while for a large file, and
                    // the counters are moved by this object's own contribution rather than written
                    // from a figure read before any of it happened.
                    //
                    // New keys only, and the delta against what was there - a multipart re-upload
                    // replaces an object rather than adding one, and this is the path a 12 GB file
                    // takes, so counting it twice was worth two of it.
                    const bool isDirectory = Database::Entity::ESM::IsDirectoryKey(key);
                    const long previousSize = existingObject ? existingObject->size : 0;
                    repo->adjustBucketCounters(bucketErn, object.size - previousSize,
                                               isDirectory || existingObject ? 0 : 1,
                                               isDirectory && !existingObject ? 1 : 0);

                    // A re-upload to the same key replaces the DB row above; drop the now-unreferenced old
                    // file - unless it was kept as a version, whose row still names it.
                    if (outcome == Database::Entity::ESM::UploadOutcome::REPLACE && existingObject && !existingObject->internalName.empty() &&
                        existingObject->internalName != internalName) {
                        removeObjectFile(*existingObject);
                    }
                    if (outcome == Database::Entity::ESM::UploadOutcome::NEW_VERSION) pruneVersions(bucket, ern);

                    log_info << "Completed upload, id: " << uploadId << ", key: " << key << ", internalName: " << internalName << ", size: " << assembledSize;

                    // Published here, at the end of the background pass, rather than when the handler
                    // accepted the upload: until the file is assembled and hashed the object exists
                    // only as an UPLOADED row, and a listener that fetched it then would get an
                    // incomplete object.
                    publishObjectEvent(replaces ? kObjectUpdated : kObjectCreated, object, bucket, owner);
                } catch (const std::exception &e) {
                    log_error << "Post-processing failed, upload id: " << uploadId << ", error: " << e.what();
                    discardPartialObject(destPath);
                } catch (...) {
                    log_error << "Post-processing failed, upload id: " << uploadId << ", unknown error";
                    discardPartialObject(destPath);
                }
            }).detach();

        log_info << "Accepted upload, id: " << request.uploadId << ", key: " << key << ", size: " << totalSize << " - post-processing in background";

        Dto::ESM::CompleteUploadResponse response;
        applyMetadata(response, *auth.user);
        response.bucketErn = bucketErn;
        response.key = key;
        response.ern = ern;
        response.size = static_cast<long>(totalSize);
        response.status = Database::Entity::ESM::ObjectStatusToString(Database::Entity::ESM::ObjectStatus::UPLOADED);

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Mirrors handlePutObject() for downloads: returns a small object's full bytes in a single
    // request/response round trip, skipping the create-download/download-part/complete-download
    // sequence entirely. Internal to the CLI/Java client's download path - "download-file" tries
    // this first and falls back to the multipart flow only if it comes back too large.
    //
    // Unlike create-download, this needs no session/scratch state at all - it looks the object up
    // by bucket/key directly, same as put-object does for the write side. The size cutoff is
    // enforced HERE rather than by the caller: since a download's size isn't known until asked
    // (unlike an upload, where the caller already has the local file stat'd), the caller declares
    // its part size as "x-euclid-part-size" and an object at or above that size is rejected with
    // HTTP 413 rather than streamed back - telling the caller to fall back to the multipart flow
    // instead of this handler ever risking an unbounded response body.
    //
    // Like download-part, the response body is raw bytes ("application/octet-stream"), not JSON.
    // The current object at a key, or one of its versions. A version ID that names the current
    // object is the current object; any other is looked for among the non-current ones, under the
    // key's ERN - which is the current object's, or derived from the bucket when there is none.
    static std::optional<Database::Entity::ESM::Object> findObjectOrVersion(const std::string &bucketErn, const std::string &key,
                                                                            const std::string &versionId) {
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto object = repo->findObjectByBucketAndKey(bucketErn, key);
        if (versionId.empty() || (object.has_value() && object->versionId == versionId)) return object;

        std::string ern;
        if (object.has_value()) {
            ern = object->ern;
        } else if (const auto bucket = repo->findBucketByErn(bucketErn); bucket.has_value()) {
            ern = Core::createEsmObjectErn(bucket->accountId, bucket->nameSpace, bucket->name + "/" + key);
        } else {
            return std::nullopt;
        }
        return repo->findObjectVersion(ern, versionId);
    }

    response<string_body> EsmServer::handleGetObject(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-object");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        const auto bucketErn = bucketErnHeader(req);
        if (bucketErn.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-bucket-ern header");
        }
        const auto key = std::string(req["x-euclid-key"]);
        if (key.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-key header");
        }

        long maxInlineSize = 0;
        try {
            maxInlineSize = std::stol(std::string(req["x-euclid-part-size"]));
        } catch (const std::exception &) {
            return ErrorResponse(req, status::bad_request, "Missing or invalid x-euclid-part-size header");
        }
        if (maxInlineSize < 1) {
            return ErrorResponse(req, status::bad_request, "x-euclid-part-size must be >= 1");
        }

        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        const auto versionId = std::string(req["x-euclid-version-id"]);
        const auto object = findObjectOrVersion(bucketErn, key, versionId);
        if (!object.has_value()) {
            return ErrorResponse(req, status::not_found, "Object not found, bucket: " + bucketErn + ", key: " + key +
                                                         (versionId.empty() ? "" : ", versionId: " + versionId));
        }
        if (!Database::Entity::ESM::IsDownloadable(object->status)) {
            return ErrorResponse(req, status::conflict, "Object is not available for download, status: " + Database::Entity::ESM::ObjectStatusToString(object->status));
        }
        if (const auto refused = refuseArchived(req, *object)) return *refused;
        if (object->size >= maxInlineSize) {
            return ErrorResponse(req, status::payload_too_large, "Object is too large for a single-request download, size: " + std::to_string(object->size));
        }
        // Reading an old version is not using the object: its lifecycle runs on the current one.
        if (versionId.empty()) noteAccess(*object);

        // The key the object was actually stored under, which is not necessarily the one the bucket
        // names today - see readKeyForObject().
        const auto readKey = readKeyForObject(object->encryptionKeyErn);
        if (!readKey.error.empty()) {
            return ErrorResponse(req, status::conflict, readKey.error);
        }

        const auto path = Core::DirUtils::FindFilePath(objectRoot(*object), object->internalName);

        std::string data;
        try {
            if (readKey.material.empty()) {
                std::ifstream in(path, std::ios::binary);
                if (!in.is_open()) {
                    log_error << "ESM could not open object file, bucket: " << bucketErn << ", key: " << key
                            << ", path: " << path.string() << ", error: " << std::strerror(errno);
                    return ErrorResponse(req, status::internal_server_error, "Could not open object file for download, bucket: " + bucketErn + ", key: " + key);
                }
                std::ostringstream buffer;
                buffer << in.rdbuf();
                data = buffer.str();
                // Refused rather than served: a file shorter than its record is one a crash cut off
                // - see Core::DirUtils::SyncFile() - and answering 200 with what is left of it is
                // how an image-processing service came to be handed an empty image as if it were
                // the object. An encrypted object needs no such check; its frames are counted.
                if (static_cast<long>(data.size()) != object->size) {
                    log_error << "ESM object file does not match its record, bucket: " << bucketErn << ", key: " << key
                            << ", path: " << path.string() << ", file: " << data.size() << " bytes, recorded: " << object->size;
                    return ErrorResponse(req, status::internal_server_error,
                                         "Object data on disk is incomplete (" + std::to_string(data.size()) + " of " + std::to_string(object->size) +
                                         " bytes), bucket: " + bucketErn + ", key: " + key);
                }
            } else {
                data = Core::ObjectCipher::DecryptWholeFile(readKey.material, path);
            }
        } catch (const std::exception &ex) {
            log_error << "ESM could not read object, bucket: " << bucketErn << ", key: " << key << ", error: " << ex.what();
            return ErrorResponse(req, status::internal_server_error, "Could not read object, bucket: " + bucketErn + ", key: " + key);
        }

        log_info << "ESM get object, bucket: " << bucketErn << ", key: " << key << ", size: " << data.size();

        response<string_body> res{status::ok, req.version()};
        // The whole object, so what it was recorded as is what it is - unlike download-part below,
        // where a slice of a JSON document is not itself JSON and stays bytes.
        res.set(field::content_type, object->contentType.empty() ? "application/octet-stream" : object->contentType);
        res.keep_alive(req.keep_alive());
        res.body() = std::move(data);
        res.prepare_payload();
        return res;
    }

    // Starts a multipart download: the mirror image of handleCreateUpload() - rather than staging
    // an empty scratch storage for the caller to fill via upload-part, it looks up the already-
    // completed object being downloaded and stages a meta file recording where download-part
    // should read bytes *from*, keyed by a download ID the caller carries for the lifetime of the
    // download.
    // Refuses a download-part or complete-download for a download the caller did not start, or
    // whose bucket they may no longer read. Every create-download has recorded its owner, so a
    // download without one is refused rather than served to anybody; its client can start again.
    static std::optional<response<string_body> > refuseForeignDownload(const request<string_body> &req, const AuthResult &auth,
                                                                       const boost::json::value &meta, const std::string &downloadId) {
        const auto *owner = meta.is_object() ? meta.as_object().if_contains("owner") : nullptr;
        if (owner == nullptr || !owner->is_string() || std::string(owner->as_string()) != auth.user->userId) {
            log_warning << "ESM download refused, not the caller's, id: " << downloadId << ", userId: " << auth.user->userId;
            return EsmServer::ErrorResponse(req, status::forbidden, "Download does not belong to the caller, id: " + downloadId);
        }
        const auto *bucketErn = meta.as_object().if_contains("bucketErn");
        if (bucketErn == nullptr || !bucketErn->is_string()) {
            return EsmServer::ErrorResponse(req, status::forbidden, "Download names no bucket, id: " + downloadId);
        }
        return denyUngrantedBucket(req, auth, std::string(bucketErn->as_string()));
    }

    response<string_body> EsmServer::handleCreateDownload(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "create-download");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CreateDownloadRequest>(jv);

        // The same checks get-object makes. This is the read every object over the inline limit
        // takes, and the download ID it hands out is all download-part asks for - so a bucket the
        // caller may not read must be refused here, before there is an ID to use.
        {
            const auto bucket = Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(request.bucketErn);
            if (!bucket.has_value()) {
                return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.bucketErn);
            }
            if (bucket->accountId != auth.user->accountId) {
                return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
            }
            if (const auto denied = denyUngrantedBucket(req, auth, request.bucketErn)) return *denied;
        }

        const auto object = findObjectOrVersion(request.bucketErn, request.key, request.versionId);
        if (!object.has_value()) {
            return ErrorResponse(req, status::not_found, "Object not found, bucket: " + request.bucketErn + ", key: " + request.key +
                                                         (request.versionId.empty() ? "" : ", versionId: " + request.versionId));
        }
        if (!Database::Entity::ESM::IsDownloadable(object->status)) {
            return ErrorResponse(req, status::conflict, "Object is not available for download, status: " + Database::Entity::ESM::ObjectStatusToString(object->status));
        }
        if (const auto refused = refuseArchived(req, *object)) return *refused;
        // Once per download, here where it starts: its parts are one use of the object, not many.
        // And only of the current one - reading an old version is not using the object.
        if (request.versionId.empty()) noteAccess(*object);

        const auto downloadId = Core::UuidUtils::CreateRandomUuid();
        const auto downloadDir = downloadDirFor(downloadId);

        std::error_code ec;
        std::filesystem::create_directories(downloadDir, ec);
        if (ec) {
            log_error << "ESM could not create download, path: " << downloadDir.string() << ", error: " << ec.message();
            return ErrorResponse(req, status::internal_server_error, "Could not create download storage");
        }

        // Records the object being downloaded so download-part can serve byte ranges using only
        // the download ID the client carries, mirroring how create-upload's meta file lets
        // upload-part/complete-upload resolve the target bucket/key.
        // "encryptionKeyErn" is here for the same reason internalName is: download-part has only the
        // download ID, and an encrypted object cannot be read a range at a time without the key it
        // was written under. "size" is the object's plaintext length either way, so the part
        // offsets download-part computes from it mean the same thing for both.
        const boost::json::value meta = {
            {"bucketErn", object->bucketErn},
            {"key", object->key},
            {"internalName", object->internalName},
            {"internalDir", object->internalDir},
            {"encryptionKeyErn", object->encryptionKeyErn},
            {"size", object->size},
            {"owner", auth.user->userId},
            {"created", Core::DateTimeUtils::ToISO8601(std::chrono::system_clock::now())},
        };
        std::ofstream metaFile(downloadDir / kDownloadMetaFile);
        metaFile << boost::json::serialize(meta);
        metaFile.close();

        log_info << "ESM download created, id: " << downloadId << ", path: " << downloadDir.string();

        Dto::ESM::CreateDownloadResponse response;
        applyMetadata(response, *auth.user);
        response.downloadId = downloadId;
        response.bucketErn = object->bucketErn;
        response.key = object->key;
        response.ern = object->ern;
        response.size = object->size;
        response.contentType = object->contentType;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Serves one byte-range part of an in-progress multipart download. Internal to the
    // create-download/download-part/complete-download workflow; the CLI's "download-file" action
    // is the only caller, requesting one part per <part-size> chunk of the object.
    //
    // The mirror image of handleUploadPart(): download ID/part number/part size travel as headers
    // (there's nothing worth putting in a JSON request body here), but where upload-part reads raw
    // bytes from the request body, download-part *writes* raw bytes to the response body -
    // "application/octet-stream", not JSON - for the same reason upload-part skips base64: parts
    // are typically the bulk of a download's bytes.
    response<string_body> EsmServer::handleDownloadPart(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "download-part");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        const auto downloadId = std::string(req["x-euclid-download-id"]);
        if (downloadId.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-download-id header");
        }

        long partNumber = 0;
        try {
            partNumber = std::stol(std::string(req["x-euclid-part-number"]));
        } catch (const std::exception &) {
            return ErrorResponse(req, status::bad_request, "Missing or invalid x-euclid-part-number header");
        }
        if (partNumber < 1) {
            return ErrorResponse(req, status::bad_request, "x-euclid-part-number must be >= 1");
        }

        long partSize = 0;
        try {
            partSize = std::stol(std::string(req["x-euclid-part-size"]));
        } catch (const std::exception &) {
            return ErrorResponse(req, status::bad_request, "Missing or invalid x-euclid-part-size header");
        }
        if (partSize < 1) {
            return ErrorResponse(req, status::bad_request, "x-euclid-part-size must be >= 1");
        }

        if (!IsTransferId(downloadId)) {
            return ErrorResponse(req, status::bad_request, "Invalid download id: " + downloadId);
        }
        const auto downloadDir = downloadDirFor(downloadId);
        if (!std::filesystem::exists(downloadDir / kDownloadMetaFile)) {
            return ErrorResponse(req, status::not_found, "Download not found, id: " + downloadId);
        }

        boost::json::value meta;
        {
            std::ifstream metaFile(downloadDir / kDownloadMetaFile);
            std::ostringstream buffer;
            buffer << metaFile.rdbuf();
            meta = boost::json::parse(buffer.str());
        }
        // A download ID reads the object for whoever started the download, and only for them: the ID
        // travels in a header and is not a credential. And only while they may still read the
        // bucket, since a grant revoked mid-download should stop the next part rather than wait
        // for the download to finish.
        if (const auto refused = refuseForeignDownload(req, auth, meta, downloadId)) return *refused;

        const auto internalName = std::string(meta.at("internalName").as_string());
        // Absent from a download created by an older ESM, whose objects were all in the data
        // directory - which is what an empty internalDir means.
        const auto *internalDirValue = meta.is_object() ? meta.as_object().if_contains("internalDir") : nullptr;
        const auto internalDir = internalDirValue != nullptr && internalDirValue->is_string() ? std::string(internalDirValue->as_string()) : std::string();
        const auto totalSize = meta.at("size").as_int64();
        // Absent from a download created by an older ESM, in which case the object predates
        // encryption at rest and is stored in the clear - which is what an empty key ERN means.
        const auto *keyErnValue = meta.is_object() ? meta.as_object().if_contains("encryptionKeyErn") : nullptr;
        const auto encryptionKeyErn = keyErnValue != nullptr && keyErnValue->is_string() ? std::string(keyErnValue->as_string()) : std::string();

        const auto offset = (partNumber - 1) * partSize;
        if (offset >= totalSize) {
            return ErrorResponse(req, status::bad_request, "Part number beyond end of object, id: " + downloadId + ", part: " + std::to_string(partNumber));
        }

        const auto readKey = readKeyForObject(encryptionKeyErn);
        if (!readKey.error.empty()) {
            return ErrorResponse(req, status::conflict, readKey.error);
        }

        const auto path = Core::DirUtils::FindFilePath(ObjectRoot(internalDir, esmDataDir()), internalName);
        const auto readSize = std::min<std::int64_t>(partSize, totalSize - offset);

        std::string data;
        try {
            if (readKey.material.empty()) {
                std::ifstream in(path, std::ios::binary);
                if (!in.is_open()) {
                    log_error << "ESM could not open object file, download id: " << downloadId
                            << ", path: " << path.string() << ", error: " << std::strerror(errno);
                    return ErrorResponse(req, status::internal_server_error, "Could not open object file for download, id: " + downloadId);
                }
                in.seekg(offset);

                data.assign(static_cast<std::size_t>(readSize), '\0');
                in.read(data.data(), static_cast<std::streamsize>(readSize));
                data.resize(static_cast<std::size_t>(in.gcount()));
                // The part asked for lies inside the recorded size, so a short read is a file a crash
                // cut off - refused rather than handed back as a short or empty part with a 200.
                if (static_cast<std::int64_t>(data.size()) != readSize) {
                    log_error << "ESM object file does not match its record, download id: " << downloadId << ", path: " << path.string()
                            << ", part: " << partNumber << ", read: " << data.size() << " of " << readSize << " bytes";
                    return ErrorResponse(req, status::internal_server_error,
                                         "Object data on disk is incomplete, download id: " + downloadId + ", part: " + std::to_string(partNumber));
                }
            } else {
                // The range is in the object's own bytes; only the frames it falls in are read and
                // decrypted, so a part of an encrypted object costs what a part costs.
                data = Core::ObjectCipher::DecryptRange(readKey.material, path, offset, readSize);
            }
        } catch (const std::exception &ex) {
            log_error << "ESM could not read object part, id: " << downloadId << ", part: " << partNumber << ", error: " << ex.what();
            return ErrorResponse(req, status::internal_server_error, "Could not read object part, id: " + downloadId);
        }

        log_debug << "ESM download part, id: " << downloadId << ", part: " << partNumber << ", size: " << data.size();

        response<string_body> res{status::ok, req.version()};
        res.set(field::content_type, "application/octet-stream");
        res.keep_alive(req.keep_alive());
        res.body() = std::move(data);
        res.prepare_payload();
        return res;
    }

    // Discards a completed (or abandoned) download's scratch meta storage. The mirror image of
    // handleCompleteUpload(), but far simpler - a download doesn't assemble or mutate anything, so
    // there's no post-processing step, just cleanup.
    response<string_body> EsmServer::handleCompleteDownload(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "complete-download");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CompleteDownloadRequest>(jv);
        log_info << "ESM CompleteDownload, id: " << request.downloadId;

        if (!IsTransferId(request.downloadId)) {
            return ErrorResponse(req, status::bad_request, "Invalid download id: " + request.downloadId);
        }
        const auto downloadDir = downloadDirFor(request.downloadId);

        // Nothing to end is not an error - a client that retries a completion it already made
        // gets the answer it got the first time. A download that is there is ended only by the
        // user who started it.
        if (std::filesystem::exists(downloadDir / kDownloadMetaFile)) {
            boost::json::value meta;
            {
                std::ifstream metaFile(downloadDir / kDownloadMetaFile);
                std::ostringstream buffer;
                buffer << metaFile.rdbuf();
                meta = boost::json::parse(buffer.str());
            }
            if (const auto refused = refuseForeignDownload(req, auth, meta, request.downloadId)) return *refused;
        }

        std::error_code ec;
        std::filesystem::remove_all(downloadDir, ec);
        if (ec)
            log_warning << "Could not remove download storage, path: " << downloadDir.string() << ", error: " << ec.message();

        return JsonResponse(req, status::ok);
    }

    response<string_body> EsmServer::handleListObjects(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-objects");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::ListObjectsRequest>(jv);

        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(request.prefix, request.matchType, matchType)) {
            return ErrorResponse(req, status::bad_request, *error);
        }
        log_info << "ESM ListObjects, bucket: " << request.bucketErn << (!request.prefix.empty() ? ", prefix: " + request.prefix : "");

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        // A syntactically valid bucketErn from another account must not leak that bucket's
        // object listing - verify the bucket actually belongs to the caller's account first.
        const auto bucket = repo->findBucketByErn(request.bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.bucketErn);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, request.bucketErn)) return *denied;

        Dto::ESM::ListObjectsResponse response;
        applyMetadata(response, *auth.user);

        // Two different questions, and the delimiter is which one was asked. Without it the
        // prefix is matched against every key and the answer is the whole subtree; with it the
        // prefix names one level, and what is below that level comes back as the directories it
        // holds rather than as the keys inside them.
        if (!request.delimiter.empty()) {
            if (request.delimiter != "/") {
                return ErrorResponse(req, status::bad_request, R"(delimiter must be "/" - it is the separator a key's parent path is cut at)");
            }
            // A level is a path that ends in its separator. Taking "USER123" to mean "USER123/"
            // would answer about a level the caller did not name - and quietly, since both exist
            // as far as a flat bucket is concerned.
            if (!request.prefix.empty() && !request.prefix.ends_with('/')) {
                return ErrorResponse(req, status::bad_request, "prefix must end in \"/\" when a delimiter is given: it names a level, not a partial key");
            }
            // A level is a path, so there is nothing to search: refused rather than ignored, so a
            // caller asking for "contains" does not get a level back and take it for the answer.
            if (matchType != Database::MatchType::Prefix) {
                return ErrorResponse(req, status::bad_request, "matchType must be prefix when a delimiter is given");
            }

            const auto level = repo->listLevel(request.bucketErn, request.prefix, request.pageSize, request.pageIndex, request.sortDirection, request.includeDirectories);
            response.objects = Dto::ESM::EsmMapper::toDto(level);
            response.total = repo->countLevel(request.bucketErn, request.prefix, request.includeDirectories);
            response.commonPrefixes = repo->listSubdirectories(request.bucketErn, request.prefix);

            log_info << "ESM got object level, bucket: " << request.bucketErn << ", level: " << request.prefix
                    << ", objects: " << response.objects.size() << ", directories: " << response.commonPrefixes.size();
            return JsonResponse(req, status::ok, response.toJson());
        }

        const std::vector<Database::Entity::ESM::Object> objects = repo->listObjects(request.bucketErn, request.prefix, request.pageSize, request.pageIndex, request.sortColumn, request.sortDirection, request.includeDirectories, matchType);
        log_info << "ESM got object list, bucket: " << request.bucketErn << ", count: " << objects.size();

        response.objects = Dto::ESM::EsmMapper::toDto(objects);
        // The whole bucket is what its counters hold - kept by every write, see
        // adjustBucketCounters() - and counting it instead is a pass over every object it has:
        // seconds on file-delivery's 7.5 million, for a number that was already stored. A prefix or
        // an expression is a question the counters cannot answer, so those are still counted.
        response.total = request.prefix.empty()
                             ? static_cast<long>(bucket->objects + (request.includeDirectories ? bucket->directories : 0))
                             : repo->countObjects(request.bucketErn, request.prefix, request.includeDirectories, matchType);

        return JsonResponse(req, status::ok, response.toJson());
    }

    response<string_body> EsmServer::handleGetObjectCount(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "get-object-count");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::GetObjectCountRequest>(jv);

        const std::optional<Database::Entity::ESM::Bucket> bucket = Database::RepositoryFactory::instance().esmRepository()->findBucketByErn(request.ern);

        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.ern);
        }
        log_info << "ESM get object count, ern: " << request.ern << ", count: " << bucket->objects;

        Dto::ESM::GetObjectCountResponse response;
        applyMetadata(response, *auth.user);
        response.ern = bucket->ern;
        response.count = bucket->objects;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Which of a bucket's objects have a file that is not the one their record describes - missing,
    // empty, cut short or too long. What a crash before the files were synced to disk left behind:
    // a row saying COMPLETED with a size and an MD5, and nothing, or nothing like it, on disk.
    //
    // One page of the bucket per call, in key order from "afterKey", and the answer says where the
    // next page starts: a bucket of millions cannot be checked inside one request, and a page that
    // carries its own cursor can be continued from anywhere, by anyone, with nothing kept here.
    // "limit" is how many objects a page looks at, not how many problems it reports - every one
    // it finds is reported.
    //
    // A stat per object, and a header read for an encrypted one; never the bytes. Objects still
    // being uploaded, archived ones (their bytes are in the month's zip, not a file) and directory
    // markers are counted as skipped.
    static response<string_body> handleVerifyObjects(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "verify-objects");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return EsmServer::ErrorResponse(req, status::bad_request, "Expected a JSON object body");
        const auto &body = jv.as_object();

        const auto stringField = [&](const char *name) {
            const auto *v = body.if_contains(name);
            return v && v->is_string() ? std::string(v->as_string()) : std::string();
        };
        const auto bucketErn = stringField("bucketErn");
        const auto afterKey = stringField("afterKey");
        if (bucketErn.empty()) return EsmServer::ErrorResponse(req, status::bad_request, R"("bucketErn" is required)");

        constexpr long kDefaultLimit = 10000;
        constexpr long kMaxLimit = 100000;
        long limit = kDefaultLimit;
        if (const auto *v = body.if_contains("limit"); v && v->is_number()) limit = static_cast<long>(v->to_number<double>());
        if (limit < 1 || limit > kMaxLimit) {
            return EsmServer::ErrorResponse(req, status::bad_request, "\"limit\" must be between 1 and " + std::to_string(kMaxLimit));
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto bucket = repo->findBucketByErn(bucketErn);
        if (!bucket.has_value()) return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucketErn);
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        const auto objects = repo->listObjectsAfter(bucketErn, afterKey, limit);

        long checked = 0;
        long skipped = 0;
        boost::json::array problems;
        for (const auto &object: objects) {
            if (Database::Entity::ESM::IsDirectoryKey(object.key) || object.status != Database::Entity::ESM::ObjectStatus::COMPLETED ||
                object.lifecycleState == Database::Entity::ESM::LifecycleState::ARCHIVED) {
                ++skipped;
                continue;
            }
            ++checked;
            const auto path = Core::DirUtils::FindFilePath(objectRoot(object), object.internalName);
            const auto problem = CheckObjectFile(path, object.size, !object.encryptionKeyErn.empty());
            if (!problem) continue;
            boost::json::object entry{
                {"key", object.key},
                {"ern", object.ern},
                {"problem", problem->kind},
                {"recordedSize", object.size},
                {"fileSize", problem->fileSize},
                {"expectedFileSize", problem->expectedSize},
                {"internalName", object.internalName},
                {"internalDir", object.internalDir},
                {"created", Core::DateTimeUtils::ToISO8601(object.created)},
            };
            if (!problem->detail.empty()) entry["detail"] = problem->detail;
            problems.push_back(std::move(entry));
        }

        // A full page may have more behind it; a short one was the end of the bucket.
        const auto nextKey = static_cast<long>(objects.size()) == limit && !objects.empty() ? objects.back().key : std::string();
        if (!problems.empty()) {
            log_warning << "ESM verify-objects found objects whose file does not match the record, bucket: " << bucketErn
                    << ", from: " << afterKey << ", checked: " << checked << ", problems: " << problems.size();
        }

        return EsmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                           {"bucketErn", bucketErn},
                                           {"afterKey", afterKey},
                                           {"scanned", static_cast<long>(objects.size())},
                                           {"checked", checked},
                                           {"skipped", skipped},
                                           {"problems", std::move(problems)},
                                           {"nextKey", nextKey},
                                       }));
    }

    response<string_body> EsmServer::handleCountObjects(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "count-objects");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CountObjectsRequest>(jv);
        if (request.ern.empty()) {
            return ErrorResponse(req, status::bad_request, "Bucket ERN missing");
        }

        Database::MatchType matchType{};
        if (const auto error = Database::ParseMatch(request.prefix, request.matchType, matchType)) {
            return ErrorResponse(req, status::bad_request, *error);
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        // The bucket is looked up first so a mistyped name is a 404 rather than a count of zero,
        // which reads as an empty bucket and is the one answer nobody can tell apart from a
        // mistake.
        const auto bucket = repo->findBucketByErn(request.ern);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.ern);
        }

        // Which bucket, now that it is known - the same check every other object action makes.
        if (const auto denied = denyUngrantedBucket(req, auth, request.ern)) return *denied;

        // The whole bucket is what its counters hold: kept by every write (adjustBucketCounters())
        // and recounted on a schedule, so one document read rather than a pass over every object -
        // seconds on file-delivery's 7.5 million. A prefix or an expression is a question the
        // counters cannot answer, and is counted.
        const bool whole = request.prefix.empty();
        const long count = whole
                               ? static_cast<long>(bucket->objects + (request.includeDirectories ? bucket->directories : 0))
                               : repo->countObjects(request.ern, request.prefix, request.includeDirectories, matchType);
        log_info << "ESM count objects, ern: " << request.ern << ", prefix: " << request.prefix
                << (request.matchType.empty() ? "" : ", matchType: " + request.matchType) << ", count: " << count
                << ", source: " << (whole ? "counter" : "count");

        Dto::ESM::CountObjectsResponse response;
        applyMetadata(response, *auth.user);
        response.ern = bucket->ern;
        response.prefix = request.prefix;
        response.includeDirectories = request.includeDirectories;
        response.count = count;
        response.matchType = request.matchType;
        response.source = whole ? "counter" : "count";

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Deletes one version of an object. A non-current version is its row and its file and
    // nothing else: the key reads as it did. The current one is replaced by the newest version
    // left, which becomes the current object - row, file and lifecycle state - so the key goes on
    // answering with the last thing that was stored in it before the version that was deleted.
    // The caller has already made sure a current version being deleted has one to fall back to.
    static response<string_body> deleteObjectVersion(const request<string_body> &req, const AuthResult &auth,
                                                     const std::string &ern, const std::string &versionId,
                                                     const std::optional<Database::Entity::ESM::Object> &current) {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        if (current.has_value() && current->versionId == versionId) {
            if (const auto denied = denyUngrantedBucket(req, auth, current->bucketErn)) return *denied;

            const auto versions = repo->listObjectVersions(ern);
            if (versions.empty()) return EsmServer::ErrorResponse(req, status::internal_server_error, "No version to fall back to");
            auto promoted = versions.front();
            promoted.oid = current->oid;
            const auto stored = repo->upsertObject(promoted);
            // upsertObject() writes neither the lifecycle nor the archive fields, so the row would
            // otherwise keep the deleted version's - and a promoted version that is archived would
            // be read from a file it does not have.
            std::ignore = repo->clearObjectLifecycle(promoted);
            if (promoted.lifecycleState != Database::Entity::ESM::LifecycleState::STANDARD || promoted.restoredUntil.has_value()) {
                std::ignore = repo->setObjectLifecycle(promoted, Database::Entity::ESM::LifecycleState::STANDARD);
            }
            repo->deleteObjectVersion(ern, promoted.versionId);
            removeObjectFile(*current);
            repo->adjustBucketCounters(current->bucketErn, promoted.size - current->size, 0);

            log_info << "ESM current version deleted, ern: " << ern << ", versionId: " << versionId << ", now current: " << promoted.versionId;
            const auto bucket = repo->findBucketByErn(current->bucketErn);
            publishObjectEvent(kObjectUpdated, stored, bucket, auth.user->userId);
            return EsmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                               {"ern", ern}, {"versionId", versionId}, {"currentVersionId", promoted.versionId}
                                           }));
        }

        const auto version = repo->findObjectVersion(ern, versionId);
        if (!version.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Object version not found, ern: " + ern + ", versionId: " + versionId);
        }
        if (const auto denied = denyUngrantedBucket(req, auth, version->bucketErn)) return *denied;

        removeObjectFile(*version);
        repo->deleteObjectVersion(ern, versionId);
        log_info << "ESM object version deleted, ern: " << ern << ", versionId: " << versionId;
        return EsmServer::JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                           {"ern", ern}, {"versionId", versionId},
                                           {"currentVersionId", current.has_value() ? current->versionId : std::string()}
                                       }));
    }

    response<string_body> EsmServer::handleDeleteObject(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-object");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::DeleteObjectRequest>(jv);
        log_info << "Storage DeleteObject, ern: " << request.ern << (request.versionId.empty() ? "" : ", versionId: " + request.versionId);

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        // Looked up before deleting so the bucket's aggregate size/objects can be adjusted -
        // without this, a bucket's stats would only ever grow, never reflecting deletions. The
        // object is also what the event below is made of, and after the delete there is nothing
        // left to describe it with.
        const auto object = repo->findObjectByErn(request.ern);

        // One version rather than the object. Deleting the current one hands the key to the newest
        // version left; deleting a non-current one changes nothing anybody reading the key sees.
        if (!request.versionId.empty() && !(object.has_value() && object->versionId == request.versionId && repo->listObjectVersions(request.ern).empty())) {
            return deleteObjectVersion(req, auth, request.ern, request.versionId, object);
        }

        std::optional<Database::Entity::ESM::Bucket> bucket;
        if (object.has_value()) {
            // Addressed by object ERN, so which bucket it belongs to is only known now - and that
            // is what a grant is written in terms of.
            if (const auto denied = denyUngrantedBucket(req, auth, object->bucketErn)) return *denied;
            bucket = repo->findBucketByErn(object->bucketErn);
            // Mirrors put-object: whichever counter the key was added to is the one it comes
            // back out of.
            const bool wasDirectory = Database::Entity::ESM::IsDirectoryKey(object->key);
            repo->adjustBucketCounters(object->bucketErn, -object->size, wasDirectory ? 0 : -1,
                                       wasDirectory ? -1 : 0);

            removeObjectFile(*object);
        }

        // The key's history goes with it: nothing could reach a version of a key that has no object.
        for (const auto &version: repo->listObjectVersions(request.ern)) removeObjectFile(version);
        repo->deleteObjectVersionsByErns({request.ern});

        repo->deleteObjectByErn(request.ern);

        // No event for a delete of something that was not there: an ERN that named no object is a
        // caller's mistake, not a change to the bucket.
        if (object.has_value()) publishObjectEvent(kObjectDeleted, *object, bucket, auth.user->userId);

        return JsonResponse(req, status::ok);
    }

    // Deletes objects from one bucket: the ones named by key, or everything under a prefix.
    //
    // Distinct from delete-object, which takes a single object ERN and is what an SDK calls per
    // object, and from purge-bucket, which is about emptying a bucket rather than removing things
    // from it. This is the middle case, and the one that was missing: a caller with a list of keys
    // in hand had to make one request per key.
    response<string_body> EsmServer::handleDeleteObjects(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-objects");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;
        if (!jv.is_object()) return ErrorResponse(req, status::bad_request, "Expected a JSON object body");

        const auto bucketErn = Core::GetStringValue(jv, "ern");
        const auto prefix = Core::GetStringValue(jv, "prefix");
        if (bucketErn.empty()) return ErrorResponse(req, status::bad_request, "ern is required");

        std::vector<std::string> keys;
        if (const auto *value = jv.as_object().if_contains("keys"); value && value->is_array()) {
            for (const auto &entry: value->as_array()) {
                if (!entry.is_string()) return ErrorResponse(req, status::bad_request, "keys must be an array of strings");
                keys.emplace_back(entry.as_string());
            }
        }

        // Naming keys and a prefix at once asks two different questions - "these" and "everything
        // under there" - and answering both would delete more than either. Refused rather than
        // guessed at, since the mistake is not recoverable.
        if (!keys.empty() && !prefix.empty()) {
            return ErrorResponse(req, status::bad_request, "Name either keys or a prefix, not both");
        }
        // Keys are exact names; a match type only says how the prefix is read, so it has nothing
        // to apply to beside them - and is refused rather than ignored, for the reason above.
        const auto matchTypeName = Core::GetStringValue(jv, "matchType");
        if (!keys.empty() && !matchTypeName.empty()) {
            return ErrorResponse(req, status::bad_request, "matchType applies to a prefix, not to keys");
        }
        Database::MatchType matchType{};
        if (keys.empty()) {
            if (const auto error = ParseBulkMatch(prefix, matchTypeName, matchType)) {
                return ErrorResponse(req, status::bad_request, *error);
            }
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(bucketErn);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + bucketErn);
        }
        if (bucket->accountId != auth.user->accountId) {
            return ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, bucketErn)) return *denied;

        const bool async = Core::GetBoolValue(jv, "async");

        // Absent means announce, which is what a purge has always done. Asking for silence is a
        // deliberate act by an operator who knows what is listening - see PurgeJob::notify.
        const auto *notifyFlag = jv.is_object() ? jv.as_object().if_contains("notify") : nullptr;
        const bool notify = notifyFlag == nullptr || !notifyFlag->is_bool() || notifyFlag->as_bool();

        if (!keys.empty()) {
            if (async) {
                removeObjectsByKeyInBackground(bucketErn, keys, bucket, auth.user->userId);
                return JsonResponse(req, status::accepted, boost::json::serialize(boost::json::object{
                                        {"ern", bucketErn},
                                        {"async", true},
                                        {"objects", static_cast<long>(keys.size())}
                                    }));
            }

            const auto removed = removeObjectsByKey(bucketErn, keys, bucket, auth.user->userId);
            repo->adjustBucketCounters(bucketErn, -removed.size, -removed.count, -removed.directories);

            log_info << "ESM DeleteObjects, bucket: " << bucket->name << ", asked: " << keys.size() << ", deleted: " << removed.count;
            return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                    {"ern", bucketErn},
                                    {"asked", static_cast<long>(keys.size())},
                                    {"objects", removed.count}
                                }));
        }

        // No keys: everything under the prefix - or matching the pattern - and everything in the
        // bucket when there is neither.
        if (async) {
            const auto pending = repo->countObjects(bucketErn, prefix, false, matchType);
            const auto jobId = removeBucketObjectsInBackground(bucketErn, prefix, auth.user->userId, false, notify, matchTypeName);
            return JsonResponse(req, status::accepted, boost::json::serialize(boost::json::object{
                                    {"ern", bucketErn},
                                    {"prefix", prefix},
                                    {"matchType", matchTypeName},
                                    {"async", true},
                                    {"jobId", jobId},
                                    {"objects", pending}
                                }));
        }

        const auto removed = removeBucketObjects(bucketErn, prefix, bucket, auth.user->userId, notify, matchType);
        repo->adjustBucketCounters(bucketErn, -removed.size, -removed.count, -removed.directories);

        log_info << "ESM DeleteObjects, bucket: " << bucket->name << ", prefix: " << prefix
                << (matchTypeName.empty() ? "" : ", matchType: " + matchTypeName) << ", deleted: " << removed.count;
        return JsonResponse(req, status::ok, boost::json::serialize(boost::json::object{
                                {"ern", bucketErn},
                                {"prefix", prefix},
                                {"matchType", matchTypeName},
                                {"objects", removed.count}
                            }));
    }

    // Removes every object of a bucket, e.g. so the (now empty) bucket can be deleted. Reuses the
    // same per-object disk cleanup as handleDeleteObject() rather than calling it directly, since
    // looking the object back up by ERN for each one would be wasted work when listObjects() already
    // has it.
    response<string_body> EsmServer::handlePurgeBucket(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "purge-bucket");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::PurgeBucketRequest>(jv);
        log_info << "ESM PurgeBucket, ern: " << request.ern << ", prefix: " << request.prefix
                << (request.matchType.empty() ? "" : ", matchType: " + request.matchType);

        Database::MatchType matchType{};
        if (const auto error = ParseBulkMatch(request.prefix, request.matchType, matchType)) {
            return ErrorResponse(req, status::bad_request, *error);
        }

        // Repository connection
        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(request.ern);
        if (!bucket.has_value()) {
            return ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.ern);
        }
        if (const auto denied = denyUngrantedBucket(req, auth, request.ern)) return *denied;
        if (Core::GetBoolValue(jv, "async")) {
            // The bucket's own total when the whole bucket goes; counted when only part of it
            // does, or the answer would promise every object for a pattern matching three.
            const long pending = request.prefix.empty()
                                     ? static_cast<long>(bucket->objects)
                                     : repo->countObjects(request.ern, request.prefix, false, matchType);
            const auto jobId = removeBucketObjectsInBackground(request.ern, request.prefix, auth.user->userId, false, true,
                                                               request.matchType);
            return JsonResponse(req, status::accepted, boost::json::serialize(boost::json::object{
                                    {"ern", request.ern},
                                    {"async", true},
                                    {"jobId", jobId},
                                    {"objects", pending}
                                }));
        }

        const auto removed = removeBucketObjects(request.ern, request.prefix, bucket, auth.user->userId, true, matchType);
        const auto purgedSize = removed.size;
        const auto purgedObjects = removed.count;
        log_info << "ESM bucket purged, ern: " << request.ern << ", count: " << purgedObjects;

        // Adjust counters by what was actually deleted rather than zeroing them out - a prefix-scoped
        // purge only removes some of the bucket's objects, so anything left outside the prefix must
        // still be reflected.
        repo->adjustBucketCounters(request.ern, -purgedSize, -purgedObjects, -removed.directories);
        log_debug << "ESM bucket updated, ern: " << request.ern << ", removed: " << purgedObjects << ", bytes: " << purgedSize;

        Dto::ESM::PurgeBucketResponse response;
        applyMetadata(response, *auth.user);
        response.ern = request.ern;
        response.count = purgedObjects;

        return JsonResponse(req, status::ok, response.toJson());
    }

    // Attributes are the one part of an object a client owns outright - everything else about it
    // (size, content type, checksum) is either the bytes it uploaded or something ESM derived from
    // them, and none of it is writable. They live behind their own actions rather than being part
    // of put-object because they outlive any single upload: re-uploading the bytes at a key is a
    // new object as far as the store is concerned, and would otherwise silently drop them.
    //
    // The four actions follow the add/set/list/delete split every other keyed collection in
    // euclid uses (bucket tags, queue tags): adding refuses a name that is already there and
    // setting refuses one that is not, so a caller that mistypes a name is told about it instead
    // of quietly creating a second attribute or overwriting a first.

    namespace {

        // Everything the four attribute actions need before touching an object: the object itself,
        // or the response explaining why the caller cannot have it.
        struct ResolvedObject {
            std::optional<Database::Entity::ESM::Object> object;
            // Carried out with it because it was looked up here anyway (the account check below
            // is what needs it), and an object event names the bucket the object is in.
            std::optional<Database::Entity::ESM::Bucket> bucket;
            std::optional<response<string_body> > error;
        };

        ResolvedObject resolveObject(const request<string_body> &req, const AuthResult &auth, const std::string &ern) {

            if (ern.empty()) {
                return {.error = EsmServer::ErrorResponse(req, status::bad_request, "ern is required")};
            }

            const auto repo = Database::RepositoryFactory::instance().esmRepository();
            auto object = repo->findObjectByErn(ern);
            if (!object.has_value()) {
                return {.error = EsmServer::ErrorResponse(req, status::not_found, "Object not found, ern: " + ern)};
            }

            // Same check list-objects makes: a syntactically valid ERN from another account must
            // not expose - or let anyone write to - that account's objects.
            auto bucket = repo->findBucketByErn(object->bucketErn);
            if (!bucket.has_value()) {
                return {.error = EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + object->bucketErn)};
            }
            if (bucket->accountId != auth.user->accountId) {
                return {.error = EsmServer::ErrorResponse(req, status::forbidden, "Object does not belong to the caller's account")};
            }
            if (!EsmServer::IsResourceAuthorized(req, object->bucketErn)) {
                return {.error = EsmServer::ErrorResponse(req, status::forbidden, "Not authorized for this bucket: " + object->bucketErn)};
            }

            return {.object = std::move(object), .bucket = std::move(bucket)};
        }

    } // namespace

    // copy-object, move-object and rename-object, which are three ways of asking for the same two
    // decisions: does the target get its own bytes, and does the source survive.
    //
    // A move does not touch the bytes at all. An object's data lives in a flat file named after
    // its internalName, and only the database row says which key that file answers to - so moving
    // is a row edit, whatever the object's size. A copy is the one that has to duplicate the file,
    // because the two objects have to be able to outlive each other: deleting either one removes
    // the file it names.
    static response<string_body> transferObject(const request<string_body> &req, const std::string &action,
                                                const std::string &sourceBucketErn, const std::string &sourceKey,
                                                const std::string &targetBucketErn, const std::string &targetKey,
                                                const bool keepSource) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", action);

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        if (sourceBucketErn.empty() || sourceKey.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "source bucket and key are required");
        }
        if (targetBucketErn.empty() || targetKey.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "target bucket and key are required");
        }
        if (sourceBucketErn == targetBucketErn && sourceKey == targetKey) {
            return EsmServer::ErrorResponse(req, status::bad_request, "source and target are the same object");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();

        const auto sourceBucket = repo->findBucketByErn(sourceBucketErn);
        if (!sourceBucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + sourceBucketErn);
        }
        const auto targetBucket = repo->findBucketByErn(targetBucketErn);
        if (!targetBucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + targetBucketErn);
        }

        // Both ends are checked: reading out of a bucket and writing into one are separate
        // permissions, and this action does both.
        if (sourceBucket->accountId != auth.user->accountId || targetBucket->accountId != auth.user->accountId) {
            return EsmServer::ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, sourceBucketErn)) return *denied;
        if (const auto denied = denyUngrantedBucket(req, auth, targetBucketErn)) return *denied;

        const auto source = repo->findObjectByBucketAndKey(sourceBucketErn, sourceKey);
        if (!source.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Object not found, bucket: " + sourceBucketErn + ", key: " + sourceKey);
        }
        // Its file is not where a copy reads from or a move leaves it, and a moved object would
        // arrive in a bucket whose rules never chose to archive it.
        if (const auto refused = refuseArchived(req, *source)) return *refused;

        // Refused rather than silently replacing: an operator who meant to overwrite can delete
        // the target first and say so, and one who mistyped a key gets told.
        if (repo->findObjectByBucketAndKey(targetBucketErn, targetKey).has_value()) {
            return EsmServer::ErrorResponse(req, status::conflict, "Object already exists, bucket: " + targetBucketErn + ", key: " + targetKey);
        }

        // Whether the bytes have to be rewritten rather than left as they are. An object is stored
        // under the key it names, and a bucket says what its objects are stored under - so an
        // object landing in a bucket whose encryption differs from its own has to be re-encrypted,
        // whether that is a plaintext object copied into an encrypted bucket, an encrypted one
        // moved out into a bucket that is not, or a move between two buckets under different keys.
        // Without this a bucket could be handed an object it cannot read back, or one sitting in
        // the clear inside a bucket that is supposed to be encrypted.
        const auto sourceKeyLookup = readKeyForObject(source->encryptionKeyErn);
        if (!sourceKeyLookup.error.empty()) {
            return EsmServer::ErrorResponse(req, status::conflict, sourceKeyLookup.error);
        }
        const auto targetKeyLookup = writeKeyForBucket(*targetBucket);
        if (!targetKeyLookup.error.empty()) {
            return EsmServer::ErrorResponse(req, status::conflict, targetKeyLookup.error);
        }
        const bool reEncrypt = source->encryptionKeyErn != targetBucket->encryptionKeyErn;

        // A move takes the key's history with it, and the versions' files are where they are, under
        // the key they were stored under. Rewriting each of them into another bucket's encryption
        // is a copy of every version - refused instead, so a move stays a row edit and nothing
        // ends up in a bucket under encryption it did not choose.
        const auto sourceVersions = keepSource ? std::vector<Database::Entity::ESM::Object>{} : repo->listObjectVersions(source->ern);
        if (!keepSource && reEncrypt && !sourceVersions.empty()) {
            return EsmServer::ErrorResponse(req, status::conflict,
                                            "Object has " + std::to_string(sourceVersions.size()) +
                                            " non-current version(s) and the target bucket's encryption differs; delete them first, or copy the object instead");
        }

        const auto sourcePath = Core::DirUtils::FindFilePath(objectRoot(*source), source->internalName);

        Database::Entity::ESM::Object target = *source;
        target.oid.clear(); // a new row, not an edit of the source's
        target.bucketErn = targetBucketErn;
        target.key = targetKey;
        target.ern = Core::createEsmObjectErn(auth.user->accountId, targetBucket->nameSpace, targetBucket->name + "/" + targetKey);
        target.encryptionKeyErn = targetBucket->encryptionKeyErn;
        target.created = std::chrono::system_clock::now();
        // A copy is a new object with no history of its own; a move is the same object, which
        // keeps its version - in a bucket with versioning, or one without that it came from.
        if (keepSource) target.versionId = targetBucket->versioning ? Database::Entity::ESM::NewVersionId() : std::string();

        // The file the move leaves behind when it had to rewrite the bytes after all; dropped once
        // no row points at it any more.
        bool supersedesSource = false;

        if (keepSource || reEncrypt) {
            // Its own copy of the bytes, under its own internal name - and in the next storage
            // directory, like any other new object. A move that keeps the bytes keeps the
            // source's directory with them (target is a copy of the source row).
            const auto storageDir = NextStorageDir(esmDataDir(), static_cast<std::uintmax_t>(std::max<long>(0, source->size)));
            if (!storageDir.has_value()) {
                log_error << "ESM could not create any storage directory, key: " << targetKey;
                return EsmServer::ErrorResponse(req, status::internal_server_error, "Could not copy object");
            }
            target.internalName = Core::UuidUtils::CreateRandomUuid();
            target.internalDir = storageDir->internalDir;
            const auto targetPath = Core::DirUtils::CreateFilePath(storageDir->root, target.internalName);

            if (reEncrypt) {
                try {
                    // Streamed frame by frame rather than read into memory: this is the path a copy
                    // of an arbitrarily large object takes.
                    Core::ObjectCipher::Transcode(sourceKeyLookup.material, sourcePath, targetKeyLookup.material, targetPath);
                } catch (const std::exception &ex) {
                    log_error << "ESM could not re-encrypt object, key: " << sourceKey << ", error: " << ex.what();
                    discardPartialObject(targetPath);
                    return EsmServer::ErrorResponse(req, status::internal_server_error, "Could not re-encrypt object for the target bucket");
                }
            } else {
                std::error_code ec;
                std::filesystem::copy_file(sourcePath, targetPath, std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) {
                    log_error << "ESM could not copy object file, key: " << sourceKey << ", error: " << ec.message();
                    return EsmServer::ErrorResponse(req, status::internal_server_error, "Could not copy object");
                }
            }
            // Before the source row goes, for a move that had to rewrite the bytes: from then on
            // this file is the only copy.
            if (!persistObjectFile(targetPath, "key: " + targetKey)) {
                discardPartialObject(targetPath);
                return EsmServer::ErrorResponse(req, status::internal_server_error, "Could not copy object");
            }
            if (!keepSource) supersedesSource = true;
        }

        if (!keepSource) {
            // The move: the same file, answering to a different key from now on - unless the bytes
            // had to be rewritten above, in which case the file it used to be is dropped below. The
            // source row goes away either way, so nothing is left pointing at it.
            repo->deleteObjectByErn(source->ern);
        }

        // The copy, or the object moved, is used by being placed; a copy's source by being read.
        target.lastAccessed = std::chrono::system_clock::now();
        if (keepSource) noteAccess(*source);

        const auto stored = repo->upsertObject(target);
        if (!keepSource && !sourceVersions.empty()) {
            std::ignore = repo->moveObjectVersions(source->ern, targetBucketErn, targetKey, stored.ern);
        }

        if (supersedesSource) {
            removeObjectFile(*source);
        }

        // Each key moves the counter it belongs to, and a marker moves the directory one rather
        // than nothing - the two ends of a move can be different kinds only if the caller renamed
        // a file into a directory key, which is why they are decided separately.
        if (Database::Entity::ESM::IsDirectoryKey(targetKey)) {
            repo->adjustBucketCounters(targetBucketErn, 0, 0, 1);
        } else {
            repo->adjustBucketCounters(targetBucketErn, stored.size, 1);
        }
        if (!keepSource) {
            if (Database::Entity::ESM::IsDirectoryKey(sourceKey)) {
                repo->adjustBucketCounters(sourceBucketErn, 0, 0, -1);
            } else {
                repo->adjustBucketCounters(sourceBucketErn, -stored.size, -1);
            }
        }

        // A move is a creation and a deletion, told in that order: a listener that keeps an index
        // of keys can apply them in the order it receives them and never have the object missing
        // from both places. A copy is only the creation.
        publishObjectEvent(kObjectCreated, stored, targetBucket, auth.user->userId);
        if (!keepSource) {
            publishObjectEvent(kObjectDeleted, *source, sourceBucket, auth.user->userId);
        }
        // Subscribers of the target bucket see an object appear, which is what happened as far as
        // anything watching that bucket is concerned - however it got there.

        log_info << "ESM " << action << ", from: " << sourceBucketErn << "/" << sourceKey
                << ", to: " << targetBucketErn << "/" << targetKey << ", size: " << stored.size;

        return EsmServer::JsonResponse(req, status::ok, Dto::ESM::EsmMapper::toDto(stored).toJson());
    }

    static response<string_body> handleCopyObject(const request<string_body> &req) {

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CopyObjectRequest>(jv);
        return transferObject(req, "copy-object", request.sourceBucketErn, request.sourceKey,
                              request.targetBucketErn, request.targetKey, true);
    }

    static response<string_body> handleMoveObject(const request<string_body> &req) {

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::CopyObjectRequest>(jv);
        return transferObject(req, "move-object", request.sourceBucketErn, request.sourceKey,
                              request.targetBucketErn, request.targetKey, false);
    }

    static response<string_body> handleRenameObject(const request<string_body> &req) {

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::RenameObjectRequest>(jv);
        // A move that cannot leave the bucket, which is the whole difference between the two.
        return transferObject(req, "rename-object", request.bucketErn, request.key,
                              request.bucketErn, request.newKey, false);
    }

    static response<string_body> handleAddObjectAttribute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "add-object-attribute");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::ObjectAttributeRequest>(jv);
        if (request.name.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "name is required");
        }
        log_info << "ESM AddObjectAttribute, ern: " << request.ern << ", name: " << request.name;

        auto [object, bucket, error] = resolveObject(req, auth, request.ern);
        if (error.has_value()) return *error;

        if (object->attributes.contains(request.name)) {
            return EsmServer::ErrorResponse(req, status::conflict, "Attribute already exists, name: " + request.name);
        }

        object->attributes[request.name] = Dto::ESM::EsmMapper::toEntity(request.value);
        const auto stored = Database::RepositoryFactory::instance().esmRepository()->upsertObject(*object);
        // An attribute change is a change to the object, and anything watching it has no other
        // way to learn about it.
        publishObjectEvent(kObjectUpdated, stored, bucket, auth.user->userId);

        Dto::ESM::ObjectAttributeResponse response;
        response.ern = stored.ern;
        response.name = request.name;
        response.value = Dto::ESM::EsmMapper::toDto(stored.attributes.at(request.name));

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleSetObjectAttribute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-object-attribute");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::ObjectAttributeRequest>(jv);
        if (request.name.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "name is required");
        }
        log_info << "ESM SetObjectAttribute, ern: " << request.ern << ", name: " << request.name;

        auto [object, bucket, error] = resolveObject(req, auth, request.ern);
        if (error.has_value()) return *error;

        if (!object->attributes.contains(request.name)) {
            return EsmServer::ErrorResponse(req, status::not_found, "Attribute not found, name: " + request.name);
        }

        object->attributes[request.name] = Dto::ESM::EsmMapper::toEntity(request.value);
        const auto stored = Database::RepositoryFactory::instance().esmRepository()->upsertObject(*object);
        // An attribute change is a change to the object, and anything watching it has no other
        // way to learn about it.
        publishObjectEvent(kObjectUpdated, stored, bucket, auth.user->userId);

        Dto::ESM::ObjectAttributeResponse response;
        response.ern = stored.ern;
        response.name = request.name;
        response.value = Dto::ESM::EsmMapper::toDto(stored.attributes.at(request.name));

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleListObjectAttributes(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-object-attributes");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::ListObjectAttributesRequest>(jv);
        log_info << "ESM ListObjectAttributes, ern: " << request.ern;

        auto [object, bucket, error] = resolveObject(req, auth, request.ern);
        if (error.has_value()) return *error;

        Dto::ESM::ListObjectAttributesResponse response;
        response.ern = object->ern;
        for (const auto &[name, value]: object->attributes) {
            response.attributes[name] = Dto::ESM::EsmMapper::toDto(value);
        }
        response.total = static_cast<long>(response.attributes.size());

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleDeleteObjectAttribute(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-object-attribute");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::DeleteObjectAttributeRequest>(jv);
        if (request.name.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "name is required");
        }
        log_info << "ESM DeleteObjectAttribute, ern: " << request.ern << ", name: " << request.name;

        auto [object, bucket, error] = resolveObject(req, auth, request.ern);
        if (error.has_value()) return *error;

        // Reported rather than ignored, for the same reason add and set are strict: a delete that
        // silently succeeds on a name nobody ever stored is the one way a typo could still go
        // unnoticed.
        if (!object->attributes.contains(request.name)) {
            return EsmServer::ErrorResponse(req, status::not_found, "Attribute not found, name: " + request.name);
        }

        object->attributes.erase(request.name);
        const auto stored = Database::RepositoryFactory::instance().esmRepository()->upsertObject(*object);
        // An attribute change is a change to the object, and anything watching it has no other
        // way to learn about it.
        publishObjectEvent(kObjectUpdated, stored, bucket, auth.user->userId);

        return EsmServer::JsonResponse(req, status::ok);
    }

    // The tag that records which application owns an object - see
    // Entity::EAP::Infrastructure::kOwnerTag. `eap apply` writes it, and what it says decides what an
    // apply adopts, refuses and removes; anybody who could write it could take an object over or
    // hand one to another application to delete. So only an administrator may write or remove it
    // through the API, whatever else their role allows on the object.
    static std::optional<response<string_body> > refuseOwnerTag(const request<string_body> &req, const std::string &userId,
                                                                const std::string &key) {
        if (key != Database::Entity::EAP::Infrastructure::kOwnerTag) return std::nullopt;
        if (Database::IsEamAdmin(*Database::RepositoryFactory::instance().eamRepository(), userId)) return std::nullopt;
        return EsmServer::ErrorResponse(req, status::forbidden,
                                        std::string("The tag ") + Database::Entity::EAP::Infrastructure::kOwnerTag
                                        + " records which application owns this, and is written by \"eap apply\"");
    }

    static response<string_body> handleAddBucketTag(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "add-bucket-tag");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, key, value] = boost::json::value_to<Dto::ESM::AddBucketTagRequest>(jv);
        log_info << "ESM AddBucketTag, ern: " << ern << ", key: " << key;
        if (const auto refused = refuseOwnerTag(req, auth.user->userId, key)) return *refused;

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        std::optional<Database::Entity::ESM::Bucket> bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        }
        bucket->tags[key] = value;
        bucket = repo->upsertBucket(bucket.value());

        return EsmServer::JsonResponse(req, status::ok);
    }

    static response<string_body> handleSetBucketTag(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "set-bucket-tag");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, key, value] = boost::json::value_to<Dto::ESM::AddBucketTagRequest>(jv);
        log_info << "ESM SetBucketTag, ern: " << ern << ", key: " << key;
        if (const auto refused = refuseOwnerTag(req, auth.user->userId, key)) return *refused;

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        std::optional<Database::Entity::ESM::Bucket> bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        }
        if (!bucket.value().tags.contains(key)) {
            return EsmServer::ErrorResponse(req, status::not_found, "Tag not found, key: " + key);
        }
        bucket->tags[key] = value;
        bucket = repo->upsertBucket(bucket.value());

        return EsmServer::JsonResponse(req, status::ok);
    }

    static response<string_body> handleDeleteBucketTag(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "delete-bucket-tag");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto [ern, key] = boost::json::value_to<Dto::ESM::DeleteBucketTagRequest>(jv);
        log_info << "ESM DeleteBucketTag, ern: " << ern << ", key: " << key;
        if (const auto refused = refuseOwnerTag(req, auth.user->userId, key)) return *refused;

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        std::optional<Database::Entity::ESM::Bucket> bucket = repo->findBucketByErn(ern);
        if (!bucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + ern);
        }
        bucket->tags.erase(key);
        bucket = repo->upsertBucket(bucket.value());

        return EsmServer::JsonResponse(req, status::ok);
    }

    // Turns on encryption at rest for a bucket: from here on, every object written to it is
    // encrypted under an EKM key before it reaches the disk, and read back through the same key.
    //
    // What this does not do is touch the objects already in the bucket. Their bytes are on disk as
    // they were stored, and they stay that way - each object records the key it is under (empty for
    // "none"), so an encrypted bucket goes on serving what it held before without anything special
    // happening, and the response says how many such objects there are. Rewriting them would be
    // re-encrypting an unbounded amount of data inside a request that is otherwise a setting, and
    // it belongs to whoever decides it is worth doing: copy them through a new bucket, or re-upload
    // them.
    //
    // The key can be named or left to this call. A named key has to exist, belong to the caller's
    // account and be usable for encryption; an unnamed one is created here as AES-256 and belongs
    // to EKM from that moment on, with the same lifecycle - "ekm list-keys" shows it, "ekm
    // delete-key" schedules it, and deleting it is what makes this bucket's objects unrecoverable.
    static response<string_body> handleEnableEncryption(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "enable-encryption");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::EnableEncryptionRequest>(jv);
        log_info << "ESM EnableEncryption, bucketErn: " << request.bucketErn << ", keyId: " << (request.keyId.empty() ? "(new key)" : request.keyId);

        if (request.bucketErn.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "Missing bucketErn");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(request.bucketErn);
        if (!bucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.bucketErn);
        }
        if (bucket->accountId != auth.user->accountId) {
            return EsmServer::ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, request.bucketErn)) return *denied;

        const auto ns = std::string(req["x-euclid-namespace"]);
        const auto ekmRepo = Database::RepositoryFactory::instance().ekmRepository();

        Database::Entity::EKM::Key key;
        bool keyCreated = false;

        if (!request.keyId.empty()) {

            // An ERN names the key outright; anything else is the key ID "ekm create-key" handed
            // back, which is only unique within an account and namespace.
            auto named = request.keyId.starts_with("ern:")
                             ? ekmRepo->findKeyByErn(request.keyId)
                             : ekmRepo->findKeyByName(auth.user->accountId, ns, request.keyId);
            if (!named.has_value()) {
                return EsmServer::ErrorResponse(req, status::not_found, "Key not found, id: " + request.keyId);
            }
            if (named->accountId != auth.user->accountId) {
                return EsmServer::ErrorResponse(req, status::forbidden, "Key does not belong to the caller's account, id: " + request.keyId);
            }
            if (named->keyMaterial.empty()) {
                return EsmServer::ErrorResponse(req, status::bad_request, "Key '" + request.keyId + "' has no key material; create a new key");
            }
            // Refused up front rather than at the first upload: a bucket pointed at a key that
            // cannot encrypt is a bucket that refuses every write, and the operator who pointed it
            // there should hear about it now.
            if (named->status != Database::Entity::EKM::KeyStatus::AVAILABLE) {
                return EsmServer::ErrorResponse(req, status::forbidden,
                                                "Key '" + request.keyId + "' is " + Database::Entity::EKM::KeyStatusToString(named->status) +
                                                " and cannot be used for encryption");
            }
            key = *named;

        } else {

            // Minted the way EKM mints keys itself - a random ID for a name, AES-256 material -
            // so the key this bucket gets is in every respect an ordinary EKM key.
            const auto keyId = Core::UuidUtils::CreateRandomUuid();

            key.accountId = auth.user->accountId;
            key.region = auth.user->region;
            key.nameSpace = ns;
            key.name = keyId;
            // A key that appeared because a bucket asked for one is the one most likely to be
            // found later by somebody with no idea what it protects - so it says so itself,
            // rather than leaving "ekm list-keys" showing an anonymous ID holding a bucket.
            key.description = "Encryption at rest for ESM bucket " + bucket->name;
            key.ern = Core::createEkmKeyErn(auth.user->accountId, keyId);
            key.algorithm = "AES";
            key.length = 256;
            key.keyMaterial = Core::CryptoUtils::GenerateAes256Key();

            key = ekmRepo->upsertKey(key);
            keyCreated = true;

            // The same event EKM publishes for a key created through it: a key that appeared
            // because a bucket asked for one is still a key, and anything watching for new keys
            // would otherwise never hear about this one.
            Database::EventBus::instance().Publish(
                "ekm.key.created",
                boost::json::value{
                    {"ern", key.ern}, {"name", key.name}, {"algorithm", key.algorithm},
                    {"length", key.length}, {"accountId", key.accountId}, {"region", key.region}
                },
                "ekm");
        }

        // Enabling encryption on a bucket that already has it under another key is a rotation, and
        // it is allowed: objects written from now on go under the new key, and the ones already
        // there keep naming the old one, so both stay readable.
        const auto previousKeyErn = bucket->encryptionKeyErn;
        bucket->encryptionKeyErn = key.ern;
        const auto saved = repo->upsertBucket(*bucket);

        // Directory markers are excluded for the same reason the bucket's own counter excludes
        // them: they hold no bytes, so there is nothing about them to encrypt.
        const auto existingObjects = repo->countObjects(saved.ern, "", false);

        log_info << "ESM bucket encryption enabled, ern: " << saved.ern << ", keyErn: " << key.ern
                << (previousKeyErn.empty() ? "" : ", previousKeyErn: " + previousKeyErn)
                << ", existingObjects: " << existingObjects;

        Database::EventBus::instance().Publish(
            "esm.bucket.modified",
            boost::json::value{
                {"ern", saved.ern}, {"name", saved.name}, {"encrypted", true},
                {"encryptionKeyErn", saved.encryptionKeyErn}, {"previousEncryptionKeyErn", previousKeyErn},
                {"accountId", saved.accountId}, {"region", saved.region}
            },
            "esm");

        Dto::ESM::EnableEncryptionResponse response;
        applyMetadata(response, *auth.user);
        response.ern = saved.ern;
        response.name = saved.name;
        response.keyErn = key.ern;
        response.keyId = key.name;
        response.algorithm = key.algorithm + "-" + std::to_string(key.length);
        response.keyCreated = keyCreated;
        response.existingObjects = existingObjects;

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    // Turns encryption at rest back off for a bucket: objects written to it from now on go to disk
    // in the clear again.
    //
    // The mirror image of enable-encryption in exactly one respect and no other. It is the same
    // kind of setting - it says what happens to the next upload or put, and nothing else - but it
    // is not an undo. Nothing already in the bucket is decrypted, or rewritten, or touched at all:
    // every object still names the key it was written under and is still read back through it, so
    // the bucket goes on serving what it holds without a client noticing anything, and the response
    // says how many such objects there are.
    //
    // Which is why the key is left strictly alone - not revoked, not scheduled for deletion. Those
    // objects are under it, and EKM is where a key's life is decided; retiring it here, on the
    // strength of a bucket setting, is how the data it is holding would be lost.
    static response<string_body> handleDisableEncryption(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "disable-encryption");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::DisableEncryptionRequest>(jv);
        log_info << "ESM DisableEncryption, bucketErn: " << request.bucketErn;

        if (request.bucketErn.empty()) {
            return EsmServer::ErrorResponse(req, status::bad_request, "Missing bucketErn");
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        auto bucket = repo->findBucketByErn(request.bucketErn);
        if (!bucket.has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.bucketErn);
        }
        if (bucket->accountId != auth.user->accountId) {
            return EsmServer::ErrorResponse(req, status::forbidden, "Bucket does not belong to the caller's account");
        }
        if (const auto denied = denyUngrantedBucket(req, auth, request.bucketErn)) return *denied;

        // A bucket that was not encrypting is not an error: the caller asked for it to end up not
        // encrypting, and it does. The empty previousKeyErn in the answer says nothing changed.
        const auto previousKeyErn = bucket->encryptionKeyErn;
        bucket->encryptionKeyErn.clear();
        const auto saved = repo->upsertBucket(*bucket);

        // Reported whatever the previous setting was, since objects encrypted under an older key
        // outlive any number of enables and disables.
        const auto encryptedObjects = repo->countEncryptedObjects(saved.ern);

        // Only to name the key in the answer - it is read, and nothing about it is written.
        std::string previousKeyId;
        if (!previousKeyErn.empty()) {
            if (const auto key = Database::RepositoryFactory::instance().ekmRepository()->findKeyByErn(previousKeyErn); key.has_value()) {
                previousKeyId = key->name;
            }
        }

        log_info << "ESM bucket encryption disabled, ern: " << saved.ern
                << (previousKeyErn.empty() ? ", was not encrypted" : ", previousKeyErn: " + previousKeyErn)
                << ", encryptedObjects: " << encryptedObjects;

        Database::EventBus::instance().Publish(
            "esm.bucket.modified",
            boost::json::value{
                {"ern", saved.ern}, {"name", saved.name}, {"encrypted", false},
                {"encryptionKeyErn", ""}, {"previousEncryptionKeyErn", previousKeyErn},
                {"accountId", saved.accountId}, {"region", saved.region}
            },
            "esm");

        Dto::ESM::DisableEncryptionResponse response;
        applyMetadata(response, *auth.user);
        response.ern = saved.ern;
        response.name = saved.name;
        response.previousKeyErn = previousKeyErn;
        response.previousKeyId = previousKeyId;
        response.encryptedObjects = encryptedObjects;

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    namespace {
        bool isEsmBucketErn(const std::string &ern) {
            return ern.starts_with("ern:esm:") && ern.find(":bucket:") != std::string::npos;
        }

        bool isEqsQueueErn(const std::string &ern) {
            return ern.starts_with("ern:eqs:") && ern.find(":queue:") != std::string::npos;
        }

        bool isEnsTopicErn(const std::string &ern) {
            return ern.starts_with("ern:ens:") && ern.find(":topic:") != std::string::npos;
        }
    } // namespace

    static response<string_body> handleSubscribe(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "subscribe");

        const auto auth = authenticate(req);
        if (!auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::SubscribeRequest>(jv);
        log_info << "ESM Subscribe, sourceErn: " << request.sourceErn << ", type: " << request.type << ", targetErn: " << request.targetErn;

        if (request.type != "SQS" && request.type != "SNS") {
            return EsmServer::ErrorResponse(req, status::bad_request, "Unsupported subscription type (only SQS and SNS are supported for now): " + request.type);
        }
        if (!isEsmBucketErn(request.sourceErn)) {
            return EsmServer::ErrorResponse(req, status::bad_request, "sourceErn is not an ESM bucket ERN: " + request.sourceErn);
        }
        if (request.type == "SQS" && !isEqsQueueErn(request.targetErn)) {
            return EsmServer::ErrorResponse(req, status::bad_request, "targetErn is not an EQS queue ERN: " + request.targetErn);
        }
        if (request.type == "SNS" && !isEnsTopicErn(request.targetErn)) {
            return EsmServer::ErrorResponse(req, status::bad_request, "targetErn is not an ENS topic ERN: " + request.targetErn);
        }

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        if (!repo->findBucketByErn(request.sourceErn).has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Bucket not found, ern: " + request.sourceErn);
        }
        if (request.type == "SQS" && !Database::RepositoryFactory::instance().eqsRepository()->findQueueByErn(request.targetErn).has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Queue not found, ern: " + request.targetErn);
        }
        if (request.type == "SNS" && !Database::RepositoryFactory::instance().ensRepository()->findTopicByErn(request.targetErn).has_value()) {
            return EsmServer::ErrorResponse(req, status::not_found, "Topic not found, ern: " + request.targetErn);
        }

        // Derived from the (sourceErn, type, targetErn) triple rather than randomly generated, so
        // that re-subscribing the same triple upserts the same document with a stable ERN instead
        // of silently reassigning its identity on every call (see ENS's identical subscribe).
        const auto subscriptionId = Core::CryptoUtils::md5Sum(request.sourceErn + ":" + request.type + ":" + request.targetErn);

        Database::Entity::ESM::Subscription subscription;
        subscription.accountId = auth.user->accountId;
        subscription.nameSpace = std::string(req["x-euclid-namespace"]);
        subscription.region = auth.user->region;
        subscription.owner = auth.user->userId;
        subscription.ern = Core::createErn("esm", auth.user->accountId, "subscription:" + subscriptionId);
        subscription.sourceErn = request.sourceErn;
        subscription.type = request.type;
        subscription.targetErn = request.targetErn;
        subscription.eventTypes = request.eventTypes;
        subscription.prefix = request.prefix;
        subscription.directories = request.directories;

        const auto saved = repo->upsertSubscription(subscription);

        Dto::ESM::SubscribeResponse response;
        response.ern = saved.ern;
        response.sourceErn = saved.sourceErn;
        response.type = saved.type;
        response.targetErn = saved.targetErn;

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    static response<string_body> handleUnsubscribe(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "unsubscribe");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::UnsubscribeRequest>(jv);
        log_info << "ESM Unsubscribe, ern: " << request.ern;

        Database::RepositoryFactory::instance().esmRepository()->deleteSubscriptionByErn(request.ern);

        return EsmServer::JsonResponse(req, status::ok);
    }

    static response<string_body> handleListSubscriptions(const request<string_body> &req) {

        Core::Monitoring::MonitoringTimer measure(kServiceTimer, kServiceCounter, "method", "list-subscriptions");

        if (const auto auth = authenticate(req); !auth.user.has_value()) return unauthorized(req, auth);

        boost::json::value jv;
        if (const auto err = EsmServer::ParseJsonBody(req, jv)) return *err;

        const auto request = boost::json::value_to<Dto::ESM::ListSubscriptionsRequest>(jv);
        log_info << "ESM ListSubscriptions, bucketErn: " << request.bucketErn;

        const auto subscriptions = Database::RepositoryFactory::instance().esmRepository()->listSubscriptionsBySourceErn(request.bucketErn);

        Dto::ESM::ListSubscriptionsResponse response;
        response.subscriptions = Dto::ESM::EsmMapper::toDto(subscriptions);
        response.total = static_cast<long>(subscriptions.size());

        return EsmServer::JsonResponse(req, status::ok, response.toJson());
    }

    // ── Request dispatcher ───────────────────────────────────────────────────

    namespace {
        // Commands the ESM service accepts via the "x-euclid-action" header.
        enum class Command {
            Unknown,
            CreateBucket,
            DeleteBucket,
            RenameBucket,
            CopyBucket,
            GetCopyJob,
            SetBucketInternal,
            SetBucketVersioning,
            SetBucketPriority,
            StopBucket,
            SetBucketLifecycle,
            GetBucketLifecycle,
            DeleteBucketLifecycle,
            ArchiveObject,
            RestoreObject,
            StartBucket,
            TouchObject,
            ListBuckets,
            GetBucket,
            GetBucketErn,
            GetBucketSize,
            GetObjectSize,
            AddBucketTag,
            SetBucketTag,
            DeleteBucketTag,
            EnableEncryption,
            DisableEncryption,
            PutObject,
            CreateUpload,
            UploadPart,
            CompleteUpload,
            AbortUpload,
            GetObject,
            CreateDownload,
            DownloadPart,
            CompleteDownload,
            GetObjectCount,
            CountObjects,
            VerifyObjects,
            ListObjects,
            CopyObject,
            MoveObject,
            RenameObject,
            AddObjectAttribute,
            SetObjectAttribute,
            ListObjectAttributes,
            ListObjectVersions,
            DeleteObjectAttribute,
            DeleteObject,
            DeleteObjects,
            PurgeBucket,
            Subscribe,
            Unsubscribe,
            ListSubscriptions,
            GetMetrics
        };
    }

    static Command commandFromString(const std::string &action) {
        if (action == "create-bucket") return Command::CreateBucket;
        if (action == "delete-bucket") return Command::DeleteBucket;
        if (action == "list-buckets") return Command::ListBuckets;
        if (action == "get-bucket") return Command::GetBucket;
        if (action == "get-bucket-ern") return Command::GetBucketErn;
        if (action == "get-bucket-size") return Command::GetBucketSize;
        if (action == "get-object-size") return Command::GetObjectSize;
        if (action == "put-object") return Command::PutObject;
        if (action == "create-upload") return Command::CreateUpload;
        if (action == "upload-part") return Command::UploadPart;
        if (action == "complete-upload") return Command::CompleteUpload;
        if (action == "abort-upload") return Command::AbortUpload;
        if (action == "get-object") return Command::GetObject;
        if (action == "create-download") return Command::CreateDownload;
        if (action == "download-part") return Command::DownloadPart;
        if (action == "complete-download") return Command::CompleteDownload;
        if (action == "list-objects") return Command::ListObjects;
        if (action == "get-object-count") return Command::GetObjectCount;
        if (action == "count-objects") return Command::CountObjects;
        if (action == "verify-objects") return Command::VerifyObjects;
        if (action == "copy-object") return Command::CopyObject;
        if (action == "move-object") return Command::MoveObject;
        if (action == "rename-object") return Command::RenameObject;
        if (action == "rename-bucket") return Command::RenameBucket;
        if (action == "copy-bucket") return Command::CopyBucket;
        if (action == "get-copy-job") return Command::GetCopyJob;
        if (action == "set-bucket-internal") return Command::SetBucketInternal;
        if (action == "set-bucket-versioning") return Command::SetBucketVersioning;
        if (action == "set-bucket-priority") return Command::SetBucketPriority;
        if (action == "stop-bucket") return Command::StopBucket;
        if (action == "start-bucket") return Command::StartBucket;
        if (action == "set-bucket-lifecycle") return Command::SetBucketLifecycle;
        if (action == "get-bucket-lifecycle") return Command::GetBucketLifecycle;
        if (action == "delete-bucket-lifecycle") return Command::DeleteBucketLifecycle;
        if (action == "archive-object") return Command::ArchiveObject;
        if (action == "restore-object") return Command::RestoreObject;
        if (action == "touch-object") return Command::TouchObject;
        if (action == "add-object-attribute") return Command::AddObjectAttribute;
        if (action == "set-object-attribute") return Command::SetObjectAttribute;
        if (action == "list-object-attributes") return Command::ListObjectAttributes;
        if (action == "list-object-versions") return Command::ListObjectVersions;
        if (action == "delete-object-attribute") return Command::DeleteObjectAttribute;
        if (action == "delete-object") return Command::DeleteObject;
        if (action == "delete-objects") return Command::DeleteObjects;
        if (action == "purge-bucket") return Command::PurgeBucket;
        if (action == "add-bucket-tag") return Command::AddBucketTag;
        if (action == "set-bucket-tag") return Command::SetBucketTag;
        if (action == "delete-bucket-tag") return Command::DeleteBucketTag;
        if (action == "enable-encryption") return Command::EnableEncryption;
        if (action == "disable-encryption") return Command::DisableEncryption;
        if (action == "subscribe") return Command::Subscribe;
        if (action == "unsubscribe") return Command::Unsubscribe;
        if (action == "list-subscriptions") return Command::ListSubscriptions;
        if (action == "get-metrics") return Command::GetMetrics;
        return Command::Unknown;
    }

    // ── EsmServer ────────────────────────────────────────────────────────────

    // Resolves the resource names clients send into the full ERNs every handler below expects.
    //
    // A client's configuration names a bucket; an ERN additionally carries the region, account and
    // namespace, which are properties of the caller's session rather than of the request.
    // Resolving here rather than in each client means one implementation instead of one per
    // language, and it bounds what a name can reach: a name always resolves inside the caller's
    // own namespace. A full ERN is passed through untouched, so every client written before this
    // keeps working and cross-namespace work stays possible.
    //
    // Installed once, in the constructor, and applied by Core::HttpActionServer::ParseJsonBody to
    // every body this process parses - so a handler added later gets it without having to know.
    static void installErnResolver() {
        Core::HttpActionServer::SetRequestRewriter([](const auto &req, boost::json::value &body) {
            if (!body.is_object()) return;
            auto &obj = body.as_object();

            const auto accountId = callerAccountId(req);
            const auto nameSpace = std::string(req["x-euclid-namespace"]);
            const auto action = std::string(req["x-euclid-action"]);

            auto resolve = [&](const char *field, const char *service, const char *type) {
                const auto it = obj.find(field);
                if (it == obj.end() || !it->value().is_string()) return;
                const auto resolved = Core::resolveErn(service, type, accountId, nameSpace, std::string(it->value().as_string()));
                it->value() = resolved;
            };

            resolve("bucketErn", "esm", "bucket");

            // A bare "ern" too, unconditionally. It names a bucket in most actions and an object,
            // message or subscription in the rest - but that distinction does not matter here,
            // because a full ERN is always passed through untouched and only a bare value is ever
            // resolved. A bare value in one of those other actions was never valid anyway, so the
            // worst this can do is fail with a different message than it used to.
            //
            // Deliberately not an action list: the wire field a DTO serialises to is not always
            // the name of its C++ member (PublishMessageRequest::topicErn is sent as "ern"), so
            // any list keyed on one would be wrong for the actions where the two disagree - which
            // is exactly how publish-message was missed.
            resolve("ern", "esm", "bucket");

            // copy-object and move-object name two buckets.
            resolve("sourceBucketErn", "esm", "bucket");
            resolve("targetBucketErn", "esm", "bucket");

            // subscribe's source is always this module's bucket; its target is an EQS queue or an
            // ENS topic, and only the request's own "type" says which - so that is what decides
            // how a bare target name is read.
            resolve("sourceErn", "esm", "bucket");
            if (const auto type = obj.find("type"); type != obj.end() && type->value().is_string()) {
                const auto isTopic = std::string(type->value().as_string()) == "SNS";
                resolve("targetErn", isTopic ? "ens" : "eqs", isTopic ? "topic" : "queue");
            }
        });
    }

    // Picks up a removal nobody is working on, if there is one.
    //
    // This is the half that makes an --async purge survive its instance. The worker thread is
    // still what does the work; this is what notices that a worker stopped - because the job it
    // claimed has had no page finish within the stale window - and starts another. One job per
    // sweep on purpose: a pool that has just come back from a restart should work through what is
    // outstanding rather than start all of it at once.
    static void resumeAbandonedPurgeJob() {

        const auto repo = Database::RepositoryFactory::instance().esmRepository();
        const auto claimed = repo->claimPurgeJob(Database::InstanceName(), std::chrono::seconds(PurgeClaimStaleSeconds()));
        if (!claimed.has_value()) return;

        log_info << "ESM resuming an abandoned background removal, jobId: " << claimed->jobId
                << ", ern: " << claimed->bucketErn << ", removed so far: " << claimed->removedObjects;
        workPurgeJob(*claimed);
    }

    EsmServer::EsmServer(std::string socketPath, const int threads) : HttpActionServer("ESM", std::move(socketPath), threads) {
        installErnResolver();

        // Runs in every instance: whichever is alive when a worker dies is the one that should
        // carry on, and there is no leader here to elect. claimPurgeJob() is atomic, so several
        // sweeping at once is a race that one of them wins rather than a problem.
        const auto period = std::chrono::seconds(Core::Configuration::instance().getOr<long>("euclid.modules.esm.purge-sweep-period", 30));
        _purgeSweepTaskId = Core::Scheduler::instance().SchedulePeriodic(
            "esm-purge-jobs",
            [] {
                try {
                    resumeAbandonedPurgeJob();
                    // Copies are resumed on the same sweep, by the same rules: claimed
                    // atomically, so several instances sweeping at once is a race one wins.
                    resumeAbandonedCopyJob();
                } catch (const std::exception &e) {
                    // A sweep that throws must not take the scheduler thread with it - the next
                    // one will find the same job still there.
                    log_error << "ESM purge job sweep failed, error: " << e.what();
                }
            },
            std::chrono::duration_cast<std::chrono::milliseconds>(period));

        // A bucket's object count and size are kept by deltas, so an upload or a delete an
        // instance was holding when it died leaves a figure that nothing corrects on its own.
        // This used to be EMO's timer: the correction stopped whenever the monitoring module did,
        // and a bucket went on reporting objects it no longer had for as long as that lasted. It
        // belongs to the module whose numbers they are.
        //
        // Claimed, unlike the purge sweep above: that one wants every instance trying, because
        // the work is per job and claimPurgeJob() settles who gets which. A recount is one piece
        // of work about every bucket, and ten instances doing it is ten times the same answer.
        const auto recountPeriod = std::chrono::seconds(
            Core::Configuration::instance().getOr<long>("euclid.modules.esm.recount-period",
                                                        // The key this moved from, so an installation that tuned it keeps its setting.
                                                        Core::Configuration::instance().getOr<long>("euclid.modules.emo.bucket-count-period", 3600)));
        _recountTaskId = Core::Scheduler::instance().SchedulePeriodic(
            "buckets-recount",
            [recountPeriod] {
                try {
                    if (!Database::ClaimPeriodicRun("esm-recount-buckets", recountPeriod)) return;
                    Database::RepositoryFactory::instance().esmRepository()->recountBuckets();
                } catch (const std::exception &e) {
                    log_error << "ESM bucket recount failed, error: " << e.what();
                }
            },
            std::chrono::duration_cast<std::chrono::milliseconds>(recountPeriod));

        // Ticks every few minutes, the same arrangement as EMO's disk usage: the claim's first call
        // only records the schedule, so a timer at the period itself would leave a fresh
        // installation without a sweep for two periods. Each run works for a bounded time and
        // stores where it stopped. A pass is started at most once per
        // euclid.modules.esm.lifecycle-sweep-period, and one that is under way is carried on at
        // every tick until it is done - a store of tens of millions of objects takes more than one
        // run, and pausing it for a whole period each time would mean days per pass.
        //
        // Two instances can end up in one pass at once, one starting it and one continuing it.
        // That costs reads, nothing else: every archive is conditional on the object being as it
        // was read, and the second to try one finds it already done.
        const auto sweepPeriod = std::chrono::seconds(std::max<long>(
            60, Core::Configuration::instance().getOr<long>("euclid.modules.esm.lifecycle-sweep-period", 3600)));
        const auto sweepBudget = std::chrono::seconds(std::max<long>(
            1, Core::Configuration::instance().getOr<long>("euclid.modules.esm.lifecycle-sweep-budget", 240)));
        const auto sweepTick = std::min<std::chrono::seconds>(sweepPeriod, std::chrono::seconds(300));
        s_lifecycleStopping = false;
        _lifecycleTaskId = Core::Scheduler::instance().SchedulePeriodic(
            "esm-lifecycle-sweep",
            [sweepPeriod, sweepBudget, sweepTick] {
                try {
                    const bool midPass = Database::RepositoryFactory::instance().esmRepository()->lifecycleCursor().has_value();
                    if (!Database::ClaimPeriodicRun(midPass ? "esm-lifecycle-sweep-continue" : "esm-lifecycle-sweep",
                                                    // Half a tick: claimed at exactly the tick,
                                                    // jitter would skip every other one.
                                                    midPass ? sweepTick / 2 : sweepPeriod))
                        return;
                    SweepLifecycle(sweepBudget);
                } catch (const std::exception &e) {
                    log_error << "ESM lifecycle sweep failed, error: " << e.what();
                }
            },
            std::chrono::duration_cast<std::chrono::milliseconds>(sweepTick),
            std::chrono::milliseconds(60000));

        Database::EventBus::instance().Subscribe("esm", "ens.bucket.delivery", handleTopicMessageDelivery);
        Database::EventBus::instance().Start("esm");
    }

    EsmServer::~EsmServer() {
        if (!_purgeSweepTaskId.empty()) std::ignore = Core::Scheduler::instance().Cancel(_purgeSweepTaskId);
        if (!_recountTaskId.empty()) std::ignore = Core::Scheduler::instance().Cancel(_recountTaskId);
        s_lifecycleStopping = true;
        if (!_lifecycleTaskId.empty()) std::ignore = Core::Scheduler::instance().Cancel(_lifecycleTaskId);
    }

    response<string_body> EsmServer::DispatchAction(const request<string_body> &req) {

        const auto action = std::string(req["x-euclid-action"]);
        if (action.empty()) {
            return ErrorResponse(req, status::bad_request, "Missing x-euclid-action header");
        }
        log_debug << "ESM action=" << action;

        switch (commandFromString(action)) {

            case Command::CreateBucket:
                return handleCreateBucket(req);

            case Command::DeleteBucket:
                return handleDeleteBucket(req);

            case Command::DeleteObject:
                return handleDeleteObject(req);

            case Command::DeleteObjects:
                return handleDeleteObjects(req);

            case Command::ListBuckets:
                return handleListBuckets(req);

            case Command::GetBucket:
                return handleGetBucket(req);

            case Command::GetBucketErn:
                return handleGetBucketErn(req);

            case Command::GetBucketSize:
                return handleGetBucketSize(req);

            case Command::GetObjectSize:
                return handleGetObjectSize(req);

            case Command::PutObject:
                return handlePutObject(req);

            case Command::CreateUpload:
                return handleCreateUpload(req);

            case Command::UploadPart:
                return handleUploadPart(req);

            case Command::CompleteUpload:
                return handleCompleteUpload(req);

            case Command::AbortUpload:
                return handleAbortUpload(req);

            case Command::GetObject:
                return handleGetObject(req);

            case Command::CreateDownload:
                return handleCreateDownload(req);

            case Command::DownloadPart:
                return handleDownloadPart(req);

            case Command::CompleteDownload:
                return handleCompleteDownload(req);

            case Command::ListObjects:
                return handleListObjects(req);

            case Command::GetObjectCount:
                return handleGetObjectCount(req);
            case Command::CountObjects:
                return handleCountObjects(req);
            case Command::VerifyObjects:
                return handleVerifyObjects(req);

            case Command::CopyObject:
                return handleCopyObject(req);

            case Command::MoveObject:
                return handleMoveObject(req);

            case Command::RenameBucket:
                return handleRenameBucket(req);

            case Command::CopyBucket:
                return handleCopyBucket(req);

            case Command::GetCopyJob:
                return handleGetCopyJob(req);

            case Command::SetBucketInternal:
                return handleSetBucketInternal(req);

            case Command::SetBucketVersioning:
                return handleSetBucketVersioning(req);

            case Command::ListObjectVersions:
                return handleListObjectVersions(req);

            case Command::SetBucketPriority:
                return handleSetBucketPriority(req);

            case Command::StopBucket:
                return handleSetBucketStopped(req, true);

            case Command::StartBucket:
                return handleSetBucketStopped(req, false);

            case Command::SetBucketLifecycle:
                return handleSetBucketLifecycle(req, false);

            case Command::GetBucketLifecycle:
                return handleGetBucketLifecycle(req);

            case Command::DeleteBucketLifecycle:
                return handleSetBucketLifecycle(req, true);

            case Command::ArchiveObject:
                return handleSetObjectArchived(req, true);

            case Command::RestoreObject:
                return handleSetObjectArchived(req, false);

            case Command::TouchObject:
                return handleTouchObject(req);

            case Command::RenameObject:
                return handleRenameObject(req);

            case Command::AddObjectAttribute:
                return handleAddObjectAttribute(req);

            case Command::SetObjectAttribute:
                return handleSetObjectAttribute(req);

            case Command::ListObjectAttributes:
                return handleListObjectAttributes(req);

            case Command::DeleteObjectAttribute:
                return handleDeleteObjectAttribute(req);

            case Command::PurgeBucket:
                return handlePurgeBucket(req);

            case Command::AddBucketTag:
                return handleAddBucketTag(req);

            case Command::SetBucketTag:
                return handleSetBucketTag(req);

            case Command::DeleteBucketTag:
                return handleDeleteBucketTag(req);

            case Command::EnableEncryption:
                return handleEnableEncryption(req);

            case Command::DisableEncryption:
                return handleDisableEncryption(req);

            case Command::Subscribe:
                return handleSubscribe(req);

            case Command::Unsubscribe:
                return handleUnsubscribe(req);

            case Command::ListSubscriptions:
                return handleListSubscriptions(req);

            case Command::Unknown:
            default:
                return ErrorResponse(req, status::not_found, "Action not implemented: " + action);
        }
    }

} // namespace Euclid::ESM