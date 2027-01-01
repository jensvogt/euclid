set(BINARY euclid-tests)

add_executable(${BINARY} SigV4Test.cpp)
set_target_properties(${BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${BINARY} COMMAND ${BINARY})

set(SCOPE_BINARY euclid-http-action-server-scope-tests)

add_executable(${SCOPE_BINARY} HttpActionServerScopeTest.cpp)
set_target_properties(${SCOPE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SCOPE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${SCOPE_BINARY} COMMAND ${SCOPE_BINARY})

set(EVENTBUS_BINARY euclid-eventbus-external-tests)

add_executable(${EVENTBUS_BINARY} EventBusExternalTest.cpp)
set_target_properties(${EVENTBUS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EVENTBUS_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EVENTBUS_BINARY} COMMAND ${EVENTBUS_BINARY})

set(CHANGE_WAITERS_BINARY euclid-change-waiters-tests)

add_executable(${CHANGE_WAITERS_BINARY} ChangeWaitersTest.cpp)
set_target_properties(${CHANGE_WAITERS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${CHANGE_WAITERS_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${CHANGE_WAITERS_BINARY} COMMAND ${CHANGE_WAITERS_BINARY})

set(EAP_APPLICATION_BINARY euclid-eap-application-tests)

add_executable(${EAP_APPLICATION_BINARY} EapApplicationTest.cpp)
set_target_properties(${EAP_APPLICATION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EAP_APPLICATION_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EAP_APPLICATION_BINARY} COMMAND ${EAP_APPLICATION_BINARY})

set(EAP_APPLICATION_BUCKET_BINARY euclid-eap-application-bucket-tests)

add_executable(${EAP_APPLICATION_BUCKET_BINARY} EapApplicationBucketTest.cpp ${CMAKE_SOURCE_DIR}/modules/eap/src/EapServer.cpp)
set_target_properties(${EAP_APPLICATION_BUCKET_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EAP_APPLICATION_BUCKET_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eap/include)
target_link_libraries(${EAP_APPLICATION_BUCKET_BINARY} PRIVATE eucliddto Boost::unit_test_framework)

add_test(NAME ${EAP_APPLICATION_BUCKET_BINARY} COMMAND ${EAP_APPLICATION_BUCKET_BINARY})

# `eap apply` and every deploy run one engine; this drives it through apply-infrastructure.
set(EAP_APPLY_INFRASTRUCTURE_BINARY euclid-eap-apply-infrastructure-tests)

add_executable(${EAP_APPLY_INFRASTRUCTURE_BINARY} EapApplyInfrastructureTest.cpp ${CMAKE_SOURCE_DIR}/modules/eap/src/EapServer.cpp)
set_target_properties(${EAP_APPLY_INFRASTRUCTURE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EAP_APPLY_INFRASTRUCTURE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eap/include)
target_link_libraries(${EAP_APPLY_INFRASTRUCTURE_BINARY} PRIVATE eucliddto Boost::unit_test_framework)

add_test(NAME ${EAP_APPLY_INFRASTRUCTURE_BINARY} COMMAND ${EAP_APPLY_INFRASTRUCTURE_BINARY})

# Workers are told apart by region, account and namespace as well as by name; driven through EAP.
set(WORKER_SCOPE_BINARY euclid-worker-scope-tests)

add_executable(${WORKER_SCOPE_BINARY} WorkerScopeTest.cpp ${CMAKE_SOURCE_DIR}/modules/eap/src/EapServer.cpp)
set_target_properties(${WORKER_SCOPE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${WORKER_SCOPE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eap/include)
target_link_libraries(${WORKER_SCOPE_BINARY} PRIVATE eucliddto Boost::unit_test_framework)

add_test(NAME ${WORKER_SCOPE_BINARY} COMMAND ${WORKER_SCOPE_BINARY})

# Who may tag a queue: an application its own delivery queue and what it is granted, and only an
# administrator the owner tag `eap apply` decides by.
set(EQS_QUEUE_TAG_BINARY euclid-eqs-queue-tag-tests)

add_executable(${EQS_QUEUE_TAG_BINARY} EqsQueueTagTest.cpp ${CMAKE_SOURCE_DIR}/modules/eqs/src/EqsServer.cpp)
set_target_properties(${EQS_QUEUE_TAG_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EQS_QUEUE_TAG_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eqs/include)
target_link_libraries(${EQS_QUEUE_TAG_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${EQS_QUEUE_TAG_BINARY} COMMAND ${EQS_QUEUE_TAG_BINARY})

# A grant on one table is a grant on that table.
set(EKV_TABLE_ACCESS_BINARY euclid-ekv-table-access-tests)

add_executable(${EKV_TABLE_ACCESS_BINARY} EkvTableAccessTest.cpp ${CMAKE_SOURCE_DIR}/modules/ekv/src/EkvServer.cpp)
set_target_properties(${EKV_TABLE_ACCESS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EKV_TABLE_ACCESS_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/ekv/include)
target_link_libraries(${EKV_TABLE_ACCESS_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${EKV_TABLE_ACCESS_BINARY} COMMAND ${EKV_TABLE_ACCESS_BINARY})

# esm stop-bucket / start-bucket: events made and held, then delivered in order.
set(ESM_STOP_BUCKET_BINARY euclid-esm-stop-bucket-tests)

add_executable(${ESM_STOP_BUCKET_BINARY} EsmStopBucketTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_STOP_BUCKET_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_STOP_BUCKET_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_STOP_BUCKET_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_STOP_BUCKET_BINARY} COMMAND ${ESM_STOP_BUCKET_BINARY})

# esm get-object-size, and get-bucket-size on a bucket that is not there.
set(ESM_OBJECT_SIZE_BINARY euclid-esm-object-size-tests)

add_executable(${ESM_OBJECT_SIZE_BINARY} EsmObjectSizeTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_OBJECT_SIZE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_OBJECT_SIZE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_OBJECT_SIZE_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_OBJECT_SIZE_BINARY} COMMAND ${ESM_OBJECT_SIZE_BINARY})

# Object::lastAccessed: which actions record it, and at most once per granularity.
set(ESM_LAST_ACCESS_BINARY euclid-esm-last-access-tests)

add_executable(${ESM_LAST_ACCESS_BINARY} EsmLastAccessTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_LAST_ACCESS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_LAST_ACCESS_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_LAST_ACCESS_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_LAST_ACCESS_BINARY} COMMAND ${ESM_LAST_ACCESS_BINARY})

# esm bucket versioning: new versions on different bytes, unchanged uploads ignored, and versions
# read, listed, deleted, purged and moved with their keys.
set(ESM_VERSIONING_BINARY euclid-esm-versioning-tests)

add_executable(${ESM_VERSIONING_BINARY} EsmVersioningTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_VERSIONING_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_VERSIONING_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_VERSIONING_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_VERSIONING_BINARY} COMMAND ${ESM_VERSIONING_BINARY})

# A list request's matchType: the pattern each type builds, and the quoting that keeps all but
# "regex" literal.
set(MATCH_TYPE_BINARY euclid-match-type-tests)

add_executable(${MATCH_TYPE_BINARY} MatchTypeTest.cpp)
set_target_properties(${MATCH_TYPE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MATCH_TYPE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${MATCH_TYPE_BINARY} COMMAND ${MATCH_TYPE_BINARY})

# esm list-buckets and list-objects with a matchType: page and total agree, and a bad pattern is a 400.
set(ESM_LIST_MATCH_BINARY euclid-esm-list-match-tests)

add_executable(${ESM_LIST_MATCH_BINARY} EsmListMatchTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_LIST_MATCH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_LIST_MATCH_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_LIST_MATCH_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_LIST_MATCH_BINARY} COMMAND ${ESM_LIST_MATCH_BINARY})

# esm create-download checks the bucket grant, a download is served only to whoever started it,
# and upload and download IDs are refused unless they are IDs ESM could have issued.
set(ESM_DOWNLOAD_GRANT_BINARY euclid-esm-download-grant-tests)

add_executable(${ESM_DOWNLOAD_GRANT_BINARY} EsmDownloadGrantTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_DOWNLOAD_GRANT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_DOWNLOAD_GRANT_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_DOWNLOAD_GRANT_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_DOWNLOAD_GRANT_BINARY} COMMAND ${ESM_DOWNLOAD_GRANT_BINARY})

# ESM lifecycle: bucket rules, STANDARD/ARCHIVED, the archive directory, restore grace, the sweep.
set(ESM_BUCKET_COPY_BINARY euclid-esm-bucket-copy-tests)

add_executable(${ESM_BUCKET_COPY_BINARY} EsmBucketCopyTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_BUCKET_COPY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_BUCKET_COPY_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_BUCKET_COPY_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_BUCKET_COPY_BINARY} COMMAND ${ESM_BUCKET_COPY_BINARY})

set(ESM_LIFECYCLE_BINARY euclid-esm-lifecycle-tests)

add_executable(${ESM_LIFECYCLE_BINARY} EsmLifecycleTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_LIFECYCLE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_LIFECYCLE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_LIFECYCLE_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_LIFECYCLE_BINARY} COMMAND ${ESM_LIFECYCLE_BINARY})

# ESM storage-dirs: new objects spread round-robin over several directories, recorded as internalDir.
set(ESM_STORAGE_DIRS_BINARY euclid-esm-storage-dirs-tests)

add_executable(${ESM_STORAGE_DIRS_BINARY} EsmStorageDirsTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_STORAGE_DIRS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_STORAGE_DIRS_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_STORAGE_DIRS_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_STORAGE_DIRS_BINARY} COMMAND ${ESM_STORAGE_DIRS_BINARY})

# The worker on the manager's own host, as EAP provisions it - docs/worker-nodes.md §13.3.
set(LOCAL_NODE_BINARY euclid-local-node-tests)

add_executable(${LOCAL_NODE_BINARY} LocalNodeTest.cpp ${CMAKE_SOURCE_DIR}/modules/eap/src/LocalNode.cpp)
set_target_properties(${LOCAL_NODE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${LOCAL_NODE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eap/include)
target_link_libraries(${LOCAL_NODE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${LOCAL_NODE_BINARY} COMMAND ${LOCAL_NODE_BINARY})

set(HTTP_SIGNATURE_BINARY euclid-http-signature-tests)

add_executable(${HTTP_SIGNATURE_BINARY} HttpSignatureTest.cpp)
set_target_properties(${HTTP_SIGNATURE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${HTTP_SIGNATURE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${HTTP_SIGNATURE_BINARY} COMMAND ${HTTP_SIGNATURE_BINARY})

set(MONITORING_BINARY euclid-monitoring-collector-tests)

add_executable(${MONITORING_BINARY} MonitoringCollectorTest.cpp)
set_target_properties(${MONITORING_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MONITORING_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${MONITORING_BINARY} COMMAND ${MONITORING_BINARY})

set(ESM_DIRECTORY_BINARY euclid-esm-directory-listing-tests)

add_executable(${ESM_DIRECTORY_BINARY} EsmDirectoryListingTest.cpp)
set_target_properties(${ESM_DIRECTORY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ESM_DIRECTORY_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${ESM_DIRECTORY_BINARY} COMMAND ${ESM_DIRECTORY_BINARY})

set(ESM_ATTRIBUTES_BINARY euclid-esm-object-attributes-tests)

add_executable(${ESM_ATTRIBUTES_BINARY} EsmObjectAttributesTest.cpp)
set_target_properties(${ESM_ATTRIBUTES_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ESM_ATTRIBUTES_BINARY} PRIVATE eucliddto euclidtransfer Boost::unit_test_framework)

add_test(NAME ${ESM_ATTRIBUTES_BINARY} COMMAND ${ESM_ATTRIBUTES_BINARY})

set(OUTBOX_BINARY euclid-gateway-outbox-tests)

add_executable(${OUTBOX_BINARY} GatewayOutboxTest.cpp)
set_target_properties(${OUTBOX_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${OUTBOX_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include)
target_link_libraries(${OUTBOX_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${OUTBOX_BINARY} COMMAND ${OUTBOX_BINARY})

set(FRONTEND_ROUTE_BINARY euclid-gateway-frontend-route-tests)

add_executable(${FRONTEND_ROUTE_BINARY} GatewayFrontendRouteTest.cpp)
set_target_properties(${FRONTEND_ROUTE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${FRONTEND_ROUTE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include)
target_link_libraries(${FRONTEND_ROUTE_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${FRONTEND_ROUTE_BINARY} COMMAND ${FRONTEND_ROUTE_BINARY})

set(WS_FRAME_BINARY euclid-gateway-ws-frame-tests)

add_executable(${WS_FRAME_BINARY} GatewayWsFrameTest.cpp)
set_target_properties(${WS_FRAME_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${WS_FRAME_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${WS_FRAME_BINARY} COMMAND ${WS_FRAME_BINARY})

set(WORKER_THREADS_BINARY euclid-wrk-threads-config-tests)

add_executable(${WORKER_THREADS_BINARY} WorkerThreadsConfigTest.cpp)
set_target_properties(${WORKER_THREADS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${WORKER_THREADS_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${WORKER_THREADS_BINARY} COMMAND ${WORKER_THREADS_BINARY})

set(LONG_POLL_BINARY euclid-long-poll-slots-tests)

add_executable(${LONG_POLL_BINARY} LongPollSlotsTest.cpp)
set_target_properties(${LONG_POLL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${LONG_POLL_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${LONG_POLL_BINARY} COMMAND ${LONG_POLL_BINARY})

set(REDRIVE_BINARY euclid-eqs-redrive-dlq-tests)

add_executable(${REDRIVE_BINARY} RedriveDlqTest.cpp)
set_target_properties(${REDRIVE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${REDRIVE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${REDRIVE_BINARY} COMMAND ${REDRIVE_BINARY})

set(ENS_PUBLISH_PRIORITY_BINARY euclid-ens-publish-priority-tests)

add_executable(${ENS_PUBLISH_PRIORITY_BINARY} EnsPublishPriorityTest.cpp)
set_target_properties(${ENS_PUBLISH_PRIORITY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ENS_PUBLISH_PRIORITY_BINARY} PRIVATE eucliddto eucliddb Boost::unit_test_framework)

add_test(NAME ${ENS_PUBLISH_PRIORITY_BINARY} COMMAND ${ENS_PUBLISH_PRIORITY_BINARY})

set(ROUTE_MATCH_BINARY euclid-eag-route-match-tests)

add_executable(${ROUTE_MATCH_BINARY} RouteMatchTest.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/RouteTable.cpp)
set_target_properties(${ROUTE_MATCH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ROUTE_MATCH_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eag/include)
target_link_libraries(${ROUTE_MATCH_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${ROUTE_MATCH_BINARY} COMMAND ${ROUTE_MATCH_BINARY})

set(SOURCE_RANGE_BINARY euclid-eag-source-range-tests)

add_executable(${SOURCE_RANGE_BINARY} SourceRangeTest.cpp)
set_target_properties(${SOURCE_RANGE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(${SOURCE_RANGE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${SOURCE_RANGE_BINARY} COMMAND ${SOURCE_RANGE_BINARY})

# ---------------------------------------------------------------------------------------------
# EAG route type
# ---------------------------------------------------------------------------------------------
set(ROUTE_TYPE_BINARY euclid-eag-route-type-tests)

add_executable(${ROUTE_TYPE_BINARY} RouteTypeTest.cpp)
set_target_properties(${ROUTE_TYPE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ROUTE_TYPE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${ROUTE_TYPE_BINARY} COMMAND ${ROUTE_TYPE_BINARY})

# ---------------------------------------------------------------------------------------------
# EAG upload key
# ---------------------------------------------------------------------------------------------
set(UPLOAD_TARGET_BINARY euclid-eag-upload-target-tests)

add_executable(${UPLOAD_TARGET_BINARY} UploadTargetTest.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/UploadTarget.cpp)
set_target_properties(${UPLOAD_TARGET_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${UPLOAD_TARGET_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eag/include)
target_link_libraries(${UPLOAD_TARGET_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${UPLOAD_TARGET_BINARY} COMMAND ${UPLOAD_TARGET_BINARY})

# ---------------------------------------------------------------------------------------------
# EAG upload streaming
# ---------------------------------------------------------------------------------------------
set(UPLOAD_STREAM_BINARY euclid-eag-upload-stream-tests)

add_executable(${UPLOAD_STREAM_BINARY} UploadStreamTest.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ProxyServer.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ClientStream.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/RouteTable.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/Backends.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/BasicAuthenticator.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ListenerCertificate.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ModuleCall.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/UploadTarget.cpp)
set_target_properties(${UPLOAD_STREAM_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${UPLOAD_STREAM_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eag/include)
target_link_libraries(${UPLOAD_STREAM_BINARY} PRIVATE eucliddb euclidcore Boost::unit_test_framework OpenSSL::SSL OpenSSL::Crypto)

add_test(NAME ${UPLOAD_STREAM_BINARY} COMMAND ${UPLOAD_STREAM_BINARY})

set(COMMAND_LINE_QUOTING_BINARY euclid-command-line-quoting-tests)

add_executable(${COMMAND_LINE_QUOTING_BINARY} CommandLineQuotingTest.cpp)
set_target_properties(${COMMAND_LINE_QUOTING_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${COMMAND_LINE_QUOTING_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${COMMAND_LINE_QUOTING_BINARY} COMMAND ${COMMAND_LINE_QUOTING_BINARY})

set(CREDENTIALS_FILE_BINARY euclid-credentials-file-tests)

add_executable(${CREDENTIALS_FILE_BINARY} CredentialsFileTest.cpp)
set_target_properties(${CREDENTIALS_FILE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

# euclidclient for Credentials, euclidcore for the JSON helpers underneath it.
target_link_libraries(${CREDENTIALS_FILE_BINARY} PRIVATE euclidclient euclidcore Boost::unit_test_framework Boost::json OpenSSL::SSL OpenSSL::Crypto)

add_test(NAME ${CREDENTIALS_FILE_BINARY} COMMAND ${CREDENTIALS_FILE_BINARY})

set(PLACEMENT_BINARY euclid-placement-tests)

add_executable(${PLACEMENT_BINARY} PlacementTest.cpp)
set_target_properties(${PLACEMENT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${PLACEMENT_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include)
target_link_libraries(${PLACEMENT_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${PLACEMENT_BINARY} COMMAND ${PLACEMENT_BINARY})

set(WORKER_RECONCILER_BINARY euclid-wrk-reconciler-tests)

add_executable(${WORKER_RECONCILER_BINARY} WorkerReconcilerTest.cpp)
set_target_properties(${WORKER_RECONCILER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${WORKER_RECONCILER_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/worker/include)
target_link_libraries(${WORKER_RECONCILER_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${WORKER_RECONCILER_BINARY} COMMAND ${WORKER_RECONCILER_BINARY})

# What a worker's Windows service may be called. Header-only and platform-independent on purpose.
set(WORKER_SERVICE_NAME_BINARY euclid-wrk-service-name-tests)

add_executable(${WORKER_SERVICE_NAME_BINARY} WorkerServiceNameTest.cpp)
set_target_properties(${WORKER_SERVICE_NAME_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${WORKER_SERVICE_NAME_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/worker/include)
target_link_libraries(${WORKER_SERVICE_NAME_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${WORKER_SERVICE_NAME_BINARY} COMMAND ${WORKER_SERVICE_NAME_BINARY})

# What euclid-wrk --setup writes for a worker per namespace - planned and rendered without touching
# the file system, so that it can be tested on every platform.
set(WORKER_SETUP_BINARY euclid-wrk-setup-tests)

add_executable(${WORKER_SETUP_BINARY} WorkerSetupTest.cpp ${CMAKE_SOURCE_DIR}/worker/src/WorkerSetup.cpp)
set_target_properties(${WORKER_SETUP_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${WORKER_SETUP_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/worker/include)
target_link_libraries(${WORKER_SETUP_BINARY} PRIVATE euclidcore Boost::json Boost::unit_test_framework)

add_test(NAME ${WORKER_SETUP_BINARY} COMMAND ${WORKER_SETUP_BINARY})

# What both the manager and euclid-wrk start an application with - Core::Launch, which is in core
# so that a worker, which does not link eucliddb, starts applications by the same rule.
set(APPLICATION_LAUNCH_BINARY euclid-application-launch-tests)

add_executable(${APPLICATION_LAUNCH_BINARY} ApplicationLaunchTest.cpp)
set_target_properties(${APPLICATION_LAUNCH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${APPLICATION_LAUNCH_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${APPLICATION_LAUNCH_BINARY} COMMAND ${APPLICATION_LAUNCH_BINARY})

# Starting a process on Windows, which the manager and euclid-wrk both do through Core::WindowsProcess.
# Builds everywhere and asserts nothing off Windows.
set(WINDOWS_PROCESS_BINARY euclid-windows-process-tests)

add_executable(${WINDOWS_PROCESS_BINARY} WindowsProcessTest.cpp)
set_target_properties(${WINDOWS_PROCESS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${WINDOWS_PROCESS_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${WINDOWS_PROCESS_BINARY} COMMAND ${WINDOWS_PROCESS_BINARY})

# The definition's half of the same: the environment and namespace an application is given, which
# the manager and EAP's renewal both ask for.
set(APPLICATION_IDENTITY_BINARY euclid-application-identity-tests)

add_executable(${APPLICATION_IDENTITY_BINARY} ApplicationIdentityTest.cpp)
set_target_properties(${APPLICATION_IDENTITY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${APPLICATION_IDENTITY_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${APPLICATION_IDENTITY_BINARY} COMMAND ${APPLICATION_IDENTITY_BINARY})

set(NODE_LEASE_BINARY euclid-node-lease-tests)

add_executable(${NODE_LEASE_BINARY} NodeLeaseTest.cpp)
set_target_properties(${NODE_LEASE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${NODE_LEASE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${NODE_LEASE_BINARY} COMMAND ${NODE_LEASE_BINARY})

set(ARTIFACT_FETCH_BINARY euclid-artifact-fetch-tests)

add_executable(${ARTIFACT_FETCH_BINARY} ArtifactFetchTest.cpp)
set_target_properties(${ARTIFACT_FETCH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ARTIFACT_FETCH_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${ARTIFACT_FETCH_BINARY} COMMAND ${ARTIFACT_FETCH_BINARY})

set(BACKEND_HOST_BINARY euclid-eag-backend-host-tests)

add_executable(${BACKEND_HOST_BINARY} BackendHostTest.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/Backends.cpp)
set_target_properties(${BACKEND_HOST_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${BACKEND_HOST_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eag/include)
target_link_libraries(${BACKEND_HOST_BINARY} PRIVATE eucliddb euclidcore Boost::unit_test_framework)

add_test(NAME ${BACKEND_HOST_BINARY} COMMAND ${BACKEND_HOST_BINARY})

set(START_ORDER_BINARY euclid-module-start-order-tests)

add_executable(${START_ORDER_BINARY} ModuleStartOrderTest.cpp)
set_target_properties(${START_ORDER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${START_ORDER_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include)
target_link_libraries(${START_ORDER_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${START_ORDER_BINARY} COMMAND ${START_ORDER_BINARY})

set(OBJECT_CIPHER_BINARY euclid-object-cipher-tests)

add_executable(${OBJECT_CIPHER_BINARY} ObjectCipherTest.cpp)
set_target_properties(${OBJECT_CIPHER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${OBJECT_CIPHER_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${OBJECT_CIPHER_BINARY} COMMAND ${OBJECT_CIPHER_BINARY})

set(TRANSFER_HOME_BINARY euclid-transfer-home-prefix-tests)

add_executable(${TRANSFER_HOME_BINARY} TransferHomePrefixTest.cpp)
set_target_properties(${TRANSFER_HOME_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TRANSFER_HOME_BINARY} PRIVATE euclidtransfer Boost::unit_test_framework)

add_test(NAME ${TRANSFER_HOME_BINARY} COMMAND ${TRANSFER_HOME_BINARY})

set(TRANSFER_AUTHORIZER_BINARY euclid-transfer-authorizer-tests)

add_executable(${TRANSFER_AUTHORIZER_BINARY} TransferAuthorizerTest.cpp)
set_target_properties(${TRANSFER_AUTHORIZER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TRANSFER_AUTHORIZER_BINARY} PRIVATE euclidtransfer Boost::unit_test_framework)

add_test(NAME ${TRANSFER_AUTHORIZER_BINARY} COMMAND ${TRANSFER_AUTHORIZER_BINARY})

set(TRANSFER_DEFINITION_BINARY euclid-transfer-definition-change-tests)

add_executable(${TRANSFER_DEFINITION_BINARY} TransferDefinitionChangeTest.cpp)
set_target_properties(${TRANSFER_DEFINITION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TRANSFER_DEFINITION_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${TRANSFER_DEFINITION_BINARY} COMMAND ${TRANSFER_DEFINITION_BINARY})

set(TRANSFER_SCOPE_BINARY euclid-transfer-storage-scope-tests)

add_executable(${TRANSFER_SCOPE_BINARY} TransferStorageScopeTest.cpp)
set_target_properties(${TRANSFER_SCOPE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TRANSFER_SCOPE_BINARY} PRIVATE euclidtransfer Boost::unit_test_framework)

add_test(NAME ${TRANSFER_SCOPE_BINARY} COMMAND ${TRANSFER_SCOPE_BINARY})

set(QUEUE_OWNERSHIP_BINARY euclid-eqs-queue-ownership-tests)

add_executable(${QUEUE_OWNERSHIP_BINARY} QueueOwnershipTest.cpp)
set_target_properties(${QUEUE_OWNERSHIP_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${QUEUE_OWNERSHIP_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${QUEUE_OWNERSHIP_BINARY} COMMAND ${QUEUE_OWNERSHIP_BINARY})

set(EQS_LIST_MESSAGES_MATCH_BINARY euclid-eqs-list-messages-match-tests)

add_executable(${EQS_LIST_MESSAGES_MATCH_BINARY} EqsListMessagesMatchTest.cpp)
set_target_properties(${EQS_LIST_MESSAGES_MATCH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EQS_LIST_MESSAGES_MATCH_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EQS_LIST_MESSAGES_MATCH_BINARY} COMMAND ${EQS_LIST_MESSAGES_MATCH_BINARY})

set(WORKING_ACCOUNT_BINARY euclid-working-account-tests)

add_executable(${WORKING_ACCOUNT_BINARY} WorkingAccountTest.cpp)
set_target_properties(${WORKING_ACCOUNT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${WORKING_ACCOUNT_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${WORKING_ACCOUNT_BINARY} COMMAND ${WORKING_ACCOUNT_BINARY})

set(CLI_COMPLETION_BINARY euclid-cli-completion-tests)

add_executable(${CLI_COMPLETION_BINARY} CliCompletionTest.cpp ../cli/src/help/CliCompletion.cpp)
set_target_properties(${CLI_COMPLETION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(${CLI_COMPLETION_BINARY} PRIVATE ../cli/include)

target_link_libraries(${CLI_COMPLETION_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${CLI_COMPLETION_BINARY} COMMAND ${CLI_COMPLETION_BINARY})

set(QUEUE_COUNTER_BINARY euclid-eqs-queue-counter-tests)

add_executable(${QUEUE_COUNTER_BINARY} QueueCounterTest.cpp)
set_target_properties(${QUEUE_COUNTER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${QUEUE_COUNTER_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${QUEUE_COUNTER_BINARY} COMMAND ${QUEUE_COUNTER_BINARY})

set(VISIBILITY_TIMEOUT_BINARY euclid-eqs-visibility-timeout-tests)

add_executable(${VISIBILITY_TIMEOUT_BINARY} VisibilityTimeoutTest.cpp)
set_target_properties(${VISIBILITY_TIMEOUT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${VISIBILITY_TIMEOUT_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${VISIBILITY_TIMEOUT_BINARY} COMMAND ${VISIBILITY_TIMEOUT_BINARY})

set(EQS_LONG_POLL_BINARY euclid-eqs-long-poll-tests)

add_executable(${EQS_LONG_POLL_BINARY} EqsLongPollTest.cpp)
set_target_properties(${EQS_LONG_POLL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EQS_LONG_POLL_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${EQS_LONG_POLL_BINARY} COMMAND ${EQS_LONG_POLL_BINARY})

set(EQS_BATCHED_RECEIVE_BINARY euclid-eqs-batched-receive-tests)

add_executable(${EQS_BATCHED_RECEIVE_BINARY} EqsBatchedReceiveTest.cpp)
set_target_properties(${EQS_BATCHED_RECEIVE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EQS_BATCHED_RECEIVE_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${EQS_BATCHED_RECEIVE_BINARY} COMMAND ${EQS_BATCHED_RECEIVE_BINARY})

set(ENS_DELETE_AFTER_DELIVERY_BINARY euclid-ens-delete-after-delivery-tests)

add_executable(${ENS_DELETE_AFTER_DELIVERY_BINARY} EnsDeleteAfterDeliveryTest.cpp)
set_target_properties(${ENS_DELETE_AFTER_DELIVERY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ENS_DELETE_AFTER_DELIVERY_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${ENS_DELETE_AFTER_DELIVERY_BINARY} COMMAND ${ENS_DELETE_AFTER_DELIVERY_BINARY})

set(REPOSITORY_CACHE_BINARY euclid-repository-cache-tests)

add_executable(${REPOSITORY_CACHE_BINARY} RepositoryCacheTest.cpp)
set_target_properties(${REPOSITORY_CACHE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${REPOSITORY_CACHE_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${REPOSITORY_CACHE_BINARY} COMMAND ${REPOSITORY_CACHE_BINARY})

set(UPDATE_MESSAGE_BODY_BINARY euclid-update-message-body-tests)

add_executable(${UPDATE_MESSAGE_BODY_BINARY} UpdateMessageBodyTest.cpp)
set_target_properties(${UPDATE_MESSAGE_BODY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${UPDATE_MESSAGE_BODY_BINARY} PRIVATE eucliddb eucliddto Boost::unit_test_framework Boost::thread)

add_test(NAME ${UPDATE_MESSAGE_BODY_BINARY} COMMAND ${UPDATE_MESSAGE_BODY_BINARY})

set(INFRASTRUCTURE_BINARY euclid-eap-infrastructure-tests)

add_executable(${INFRASTRUCTURE_BINARY} InfrastructureDeclarationTest.cpp)
set_target_properties(${INFRASTRUCTURE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${INFRASTRUCTURE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${INFRASTRUCTURE_BINARY} COMMAND ${INFRASTRUCTURE_BINARY})

set(BUCKET_PRIORITY_BINARY euclid-esm-bucket-priority-tests)

add_executable(${BUCKET_PRIORITY_BINARY} BucketPriorityTest.cpp)
set_target_properties(${BUCKET_PRIORITY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${BUCKET_PRIORITY_BINARY} PRIVATE eucliddb eucliddto Boost::unit_test_framework)

add_test(NAME ${BUCKET_PRIORITY_BINARY} COMMAND ${BUCKET_PRIORITY_BINARY})

set(BUCKET_COUNTER_BINARY euclid-esm-bucket-counter-tests)

add_executable(${BUCKET_COUNTER_BINARY} BucketCounterTest.cpp)
set_target_properties(${BUCKET_COUNTER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${BUCKET_COUNTER_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${BUCKET_COUNTER_BINARY} COMMAND ${BUCKET_COUNTER_BINARY})

set(PURGE_PAGING_BINARY euclid-esm-purge-paging-tests)

add_executable(${PURGE_PAGING_BINARY} PurgePagingTest.cpp)
set_target_properties(${PURGE_PAGING_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${PURGE_PAGING_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${PURGE_PAGING_BINARY} COMMAND ${PURGE_PAGING_BINARY})

set(PURGE_JOB_BINARY euclid-esm-purge-job-tests)

add_executable(${PURGE_JOB_BINARY} PurgeJobTest.cpp)
set_target_properties(${PURGE_JOB_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${PURGE_JOB_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${PURGE_JOB_BINARY} COMMAND ${PURGE_JOB_BINARY})

set(STICKY_CALL_BINARY euclid-sticky-call-tests)

add_executable(${STICKY_CALL_BINARY} StickyCallTest.cpp)
set_target_properties(${STICKY_CALL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(${STICKY_CALL_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/extern/common/include)

target_link_libraries(${STICKY_CALL_BINARY} PRIVATE eucliddb euclidcore Boost::unit_test_framework)

add_test(NAME ${STICKY_CALL_BINARY} COMMAND ${STICKY_CALL_BINARY})

set(DELETE_IF_EMPTY_BINARY euclid-delete-if-empty-tests)

add_executable(${DELETE_IF_EMPTY_BINARY} DeleteIfEmptyTest.cpp)
set_target_properties(${DELETE_IF_EMPTY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${DELETE_IF_EMPTY_BINARY} PRIVATE eucliddb eucliddto euclidcore Boost::unit_test_framework)

add_test(NAME ${DELETE_IF_EMPTY_BINARY} COMMAND ${DELETE_IF_EMPTY_BINARY})

set(DEFERRED_INDEX_BINARY euclid-deferred-index-tests)

add_executable(${DEFERRED_INDEX_BINARY} DeferredIndexTest.cpp)
set_target_properties(${DEFERRED_INDEX_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${DEFERRED_INDEX_BINARY} PRIVATE eucliddb eucliddto euclidcore Boost::unit_test_framework)

add_test(NAME ${DEFERRED_INDEX_BINARY} COMMAND ${DEFERRED_INDEX_BINARY})

set(MODULE_CALL_HEADER_BINARY euclid-module-call-header-tests)

add_executable(${MODULE_CALL_HEADER_BINARY} ModuleCallHeaderTest.cpp ${CMAKE_SOURCE_DIR}/extern/common/src/TransferContext.cpp)
set_target_properties(${MODULE_CALL_HEADER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(${MODULE_CALL_HEADER_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/extern/common/include)

target_link_libraries(${MODULE_CALL_HEADER_BINARY} PRIVATE eucliddb euclidcore Boost::unit_test_framework)

add_test(NAME ${MODULE_CALL_HEADER_BINARY} COMMAND ${MODULE_CALL_HEADER_BINARY})

set(BACKLOG_TARGET_BINARY euclid-backlog-target-tests)

add_executable(${BACKLOG_TARGET_BINARY} BacklogTargetTest.cpp)
set_target_properties(${BACKLOG_TARGET_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(${BACKLOG_TARGET_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include)

target_link_libraries(${BACKLOG_TARGET_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${BACKLOG_TARGET_BINARY} COMMAND ${BACKLOG_TARGET_BINARY})

set(GATEWAY_MODULES_BINARY euclid-gateway-module-list-tests)

add_executable(${GATEWAY_MODULES_BINARY} GatewayModuleListTest.cpp)
set_target_properties(${GATEWAY_MODULES_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_compile_definitions(${GATEWAY_MODULES_BINARY} PRIVATE EUCLID_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

target_link_libraries(${GATEWAY_MODULES_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${GATEWAY_MODULES_BINARY} COMMAND ${GATEWAY_MODULES_BINARY})

set(AUDIT_EVENT_BINARY euclid-audit-event-tests)

add_executable(${AUDIT_EVENT_BINARY} AuditEventTest.cpp)
set_target_properties(${AUDIT_EVENT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${AUDIT_EVENT_BINARY} PRIVATE eucliddb euclidcore Boost::unit_test_framework)

add_test(NAME ${AUDIT_EVENT_BINARY} COMMAND ${AUDIT_EVENT_BINARY})

set(SCHEDULER_SHUTDOWN_BINARY euclid-scheduler-shutdown-tests)

add_executable(${SCHEDULER_SHUTDOWN_BINARY} SchedulerShutdownTest.cpp)
set_target_properties(${SCHEDULER_SHUTDOWN_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SCHEDULER_SHUTDOWN_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${SCHEDULER_SHUTDOWN_BINARY} COMMAND ${SCHEDULER_SHUTDOWN_BINARY})

set(BACKGROUND_WORK_BINARY euclid-background-work-tests)

add_executable(${BACKGROUND_WORK_BINARY} BackgroundWorkTest.cpp)
set_target_properties(${BACKGROUND_WORK_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${BACKGROUND_WORK_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${BACKGROUND_WORK_BINARY} COMMAND ${BACKGROUND_WORK_BINARY})

set(UPLOAD_STATUS_BINARY euclid-object-upload-status-tests)

add_executable(${UPLOAD_STATUS_BINARY} ObjectUploadStatusTest.cpp)
set_target_properties(${UPLOAD_STATUS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${UPLOAD_STATUS_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${UPLOAD_STATUS_BINARY} COMMAND ${UPLOAD_STATUS_BINARY})

set(ENS_RESEND_BINARY euclid-ens-resend-tests)

add_executable(${ENS_RESEND_BINARY} EnsResendTest.cpp)
set_target_properties(${ENS_RESEND_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ENS_RESEND_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${ENS_RESEND_BINARY} COMMAND ${ENS_RESEND_BINARY})

set(APPLICATION_LOAD_BINARY euclid-application-load-tests)

add_executable(${APPLICATION_LOAD_BINARY} ApplicationLoadTest.cpp)
set_target_properties(${APPLICATION_LOAD_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${APPLICATION_LOAD_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${APPLICATION_LOAD_BINARY} COMMAND ${APPLICATION_LOAD_BINARY})

set(INSTANCE_HOST_BINARY euclid-instance-host-tests)

add_executable(${INSTANCE_HOST_BINARY} InstanceHostTest.cpp)
set_target_properties(${INSTANCE_HOST_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${INSTANCE_HOST_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${INSTANCE_HOST_BINARY} COMMAND ${INSTANCE_HOST_BINARY})

set(MODULE_DOCUMENT_BINARY euclid-module-document-tests)

add_executable(${MODULE_DOCUMENT_BINARY} ModuleDocumentTest.cpp)
set_target_properties(${MODULE_DOCUMENT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MODULE_DOCUMENT_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${MODULE_DOCUMENT_BINARY} COMMAND ${MODULE_DOCUMENT_BINARY})

set(CERTIFICATE_BINARY euclid-certificate-utils-tests)

add_executable(${CERTIFICATE_BINARY} CertificateUtilsTest.cpp)
set_target_properties(${CERTIFICATE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${CERTIFICATE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${CERTIFICATE_BINARY} COMMAND ${CERTIFICATE_BINARY})

set(DIR_UTILS_BINARY euclid-dir-utils-tests)

add_executable(${DIR_UTILS_BINARY} DirUtilsTest.cpp)
set_target_properties(${DIR_UTILS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${DIR_UTILS_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${DIR_UTILS_BINARY} COMMAND ${DIR_UTILS_BINARY})

# The appendable zip ESM archives into, read back by offset, by listing, and by libarchive.
set(ARCHIVE_ZIP_BINARY euclid-archive-zip-tests)

add_executable(${ARCHIVE_ZIP_BINARY} ArchiveZipTest.cpp)
set_target_properties(${ARCHIVE_ZIP_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ARCHIVE_ZIP_BINARY} PRIVATE euclidcore LibArchive::LibArchive Boost::unit_test_framework)

add_test(NAME ${ARCHIVE_ZIP_BINARY} COMMAND ${ARCHIVE_ZIP_BINARY})

# ---------------------------------------------------------------------------------------------
# JSON log format
# ---------------------------------------------------------------------------------------------
set(JSON_LOG_BINARY euclid-json-log-format-tests)

add_executable(${JSON_LOG_BINARY} JsonLogFormatTest.cpp)
set_target_properties(${JSON_LOG_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${JSON_LOG_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${JSON_LOG_BINARY} COMMAND ${JSON_LOG_BINARY})

set(SINK_LEVEL_BINARY euclid-sink-level-tests)

add_executable(${SINK_LEVEL_BINARY} SinkLevelTest.cpp)
set_target_properties(${SINK_LEVEL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SINK_LEVEL_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${SINK_LEVEL_BINARY} COMMAND ${SINK_LEVEL_BINARY})

set(LOG_CHANNEL_BINARY euclid-log-channel-tests)

add_executable(${LOG_CHANNEL_BINARY} LogChannelTest.cpp)
set_target_properties(${LOG_CHANNEL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${LOG_CHANNEL_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${LOG_CHANNEL_BINARY} COMMAND ${LOG_CHANNEL_BINARY})

# euclid.logging.application-files: a log file per application, rotated in its own directory.
set(APPLICATION_LOG_FILE_BINARY euclid-application-log-file-tests)

add_executable(${APPLICATION_LOG_FILE_BINARY} ApplicationLogFileTest.cpp)
set_target_properties(${APPLICATION_LOG_FILE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${APPLICATION_LOG_FILE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${APPLICATION_LOG_FILE_BINARY} COMMAND ${APPLICATION_LOG_FILE_BINARY})

set(MODULE_LOG_LEVEL_BINARY euclid-module-log-level-tests)

add_executable(${MODULE_LOG_LEVEL_BINARY} ModuleLogLevelTest.cpp)
set_target_properties(${MODULE_LOG_LEVEL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MODULE_LOG_LEVEL_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${MODULE_LOG_LEVEL_BINARY} COMMAND ${MODULE_LOG_LEVEL_BINARY})

set(SECRET_BINARY euclid-ess-secret-tests)

add_executable(${SECRET_BINARY} SecretTest.cpp)
set_target_properties(${SECRET_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SECRET_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${SECRET_BINARY} COMMAND ${SECRET_BINARY})

set(DOCUMENT_STORE_BINARY euclid-emd-document-store-tests)

add_executable(${DOCUMENT_STORE_BINARY} DocumentStoreTest.cpp)
set_target_properties(${DOCUMENT_STORE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${DOCUMENT_STORE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${DOCUMENT_STORE_BINARY} COMMAND ${DOCUMENT_STORE_BINARY})

set(EVENT_BUS_MEMORY_BINARY euclid-eventbus-memory-tests)

add_executable(${EVENT_BUS_MEMORY_BINARY} EventBusMemoryTest.cpp)
set_target_properties(${EVENT_BUS_MEMORY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EVENT_BUS_MEMORY_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EVENT_BUS_MEMORY_BINARY} COMMAND ${EVENT_BUS_MEMORY_BINARY})

set(MONITORING_BACKEND_BINARY euclid-emo-backend-tests)

add_executable(${MONITORING_BACKEND_BINARY} MonitoringBackendTest.cpp)
set_target_properties(${MONITORING_BACKEND_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MONITORING_BACKEND_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${MONITORING_BACKEND_BINARY} COMMAND ${MONITORING_BACKEND_BINARY})

set(ALERT_EVALUATOR_BINARY euclid-alert-evaluator-tests)

add_executable(${ALERT_EVALUATOR_BINARY} AlertEvaluatorTest.cpp)
set_target_properties(${ALERT_EVALUATOR_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ALERT_EVALUATOR_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/emo/include)
target_link_libraries(${ALERT_EVALUATOR_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${ALERT_EVALUATOR_BINARY} COMMAND ${ALERT_EVALUATOR_BINARY})

# disk-used-percent: a filesystem's fullness as a share of its size, the root reserve counted used.
set(EMO_DISK_SPACE_BINARY euclid-emo-disk-space-tests)

add_executable(${EMO_DISK_SPACE_BINARY} EmoDiskSpaceTest.cpp)
set_target_properties(${EMO_DISK_SPACE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EMO_DISK_SPACE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/emo/include)
target_link_libraries(${EMO_DISK_SPACE_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${EMO_DISK_SPACE_BINARY} COMMAND ${EMO_DISK_SPACE_BINARY})

set(TTL_CACHE_BINARY euclid-ttl-cache-tests)

add_executable(${TTL_CACHE_BINARY} TtlCacheTest.cpp)
set_target_properties(${TTL_CACHE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TTL_CACHE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${TTL_CACHE_BINARY} COMMAND ${TTL_CACHE_BINARY})

set(RETENTION_BINARY euclid-eqs-message-retention-tests)

add_executable(${RETENTION_BINARY} MessageRetentionTest.cpp)
set_target_properties(${RETENTION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${RETENTION_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${RETENTION_BINARY} COMMAND ${RETENTION_BINARY})

set(CONTENT_TYPE_BINARY euclid-content-type-tests)

add_executable(${CONTENT_TYPE_BINARY} ContentTypeTest.cpp)
set_target_properties(${CONTENT_TYPE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${CONTENT_TYPE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${CONTENT_TYPE_BINARY} COMMAND ${CONTENT_TYPE_BINARY})

set(OIDC_BINARY euclid-oidc-tests)

add_executable(${OIDC_BINARY} OidcTest.cpp)
set_target_properties(${OIDC_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${OIDC_BINARY} PRIVATE euclidcore jwt-cpp::jwt-cpp OpenSSL::SSL OpenSSL::Crypto Boost::unit_test_framework)

add_test(NAME ${OIDC_BINARY} COMMAND ${OIDC_BINARY})

set(SAML_BINARY euclid-saml-tests)

add_executable(${SAML_BINARY} SamlTest.cpp)
set_target_properties(${SAML_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SAML_BINARY} PRIVATE euclidcore LibXml2::LibXml2
        unofficial::xmlsec::xmlsec1 unofficial::xmlsec::xmlsec1-openssl
        OpenSSL::SSL OpenSSL::Crypto Boost::unit_test_framework)

add_test(NAME ${SAML_BINARY} COMMAND ${SAML_BINARY})

set(ONELOGIN_BINARY euclid-onelogin-tests)

add_executable(${ONELOGIN_BINARY} OneLoginTest.cpp ${CMAKE_SOURCE_DIR}/cli/src/eam/OneLogin.cpp)
set_target_properties(${ONELOGIN_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ONELOGIN_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/cli/include)
target_link_libraries(${ONELOGIN_BINARY} PRIVATE euclidcore Boost::json OpenSSL::SSL OpenSSL::Crypto Boost::unit_test_framework)

add_test(NAME ${ONELOGIN_BINARY} COMMAND ${ONELOGIN_BINARY})

set(EDS_DNS_BINARY euclid-eds-dns-tests)

add_executable(${EDS_DNS_BINARY} EdsDnsTest.cpp ${CMAKE_SOURCE_DIR}/modules/eds/src/DnsMessage.cpp
        ${CMAKE_SOURCE_DIR}/modules/eds/src/Resolver.cpp ${CMAKE_SOURCE_DIR}/modules/eds/src/Catalog.cpp
        ${CMAKE_SOURCE_DIR}/modules/eds/src/DnsListener.cpp)
set_target_properties(${EDS_DNS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EDS_DNS_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eds/include)
target_link_libraries(${EDS_DNS_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${EDS_DNS_BINARY} COMMAND ${EDS_DNS_BINARY})

set(EAG_ROUTE_BINARY euclid-eag-route-tests)

add_executable(${EAG_ROUTE_BINARY} EagRouteTest.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/EagServer.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ProxyServer.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/RouteTable.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/Backends.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/BasicAuthenticator.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ClientStream.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/ListenerCertificate.cpp
        ${CMAKE_SOURCE_DIR}/modules/eag/src/ModuleCall.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/UploadTarget.cpp)
set_target_properties(${EAG_ROUTE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EAG_ROUTE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eag/include)
target_link_libraries(${EAG_ROUTE_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework OpenSSL::SSL OpenSSL::Crypto)

add_test(NAME ${EAG_ROUTE_BINARY} COMMAND ${EAG_ROUTE_BINARY})

set(EDS_UPDATE_BINARY euclid-eds-update-tests)

add_executable(${EDS_UPDATE_BINARY} EdsUpdateTest.cpp ${CMAKE_SOURCE_DIR}/modules/eds/src/EdsServer.cpp
        ${CMAKE_SOURCE_DIR}/modules/eds/src/DnsMessage.cpp ${CMAKE_SOURCE_DIR}/modules/eds/src/Resolver.cpp
        ${CMAKE_SOURCE_DIR}/modules/eds/src/Catalog.cpp ${CMAKE_SOURCE_DIR}/modules/eds/src/DnsListener.cpp)
set_target_properties(${EDS_UPDATE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EDS_UPDATE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eds/include)
target_link_libraries(${EDS_UPDATE_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${EDS_UPDATE_BINARY} COMMAND ${EDS_UPDATE_BINARY})

set(EKV_VALUE_BINARY euclid-ekv-value-tests)

add_executable(${EKV_VALUE_BINARY} EkvValueTest.cpp)
set_target_properties(${EKV_VALUE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${EKV_VALUE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EKV_VALUE_BINARY} COMMAND ${EKV_VALUE_BINARY})

set(TOPIC_RETENTION_BINARY euclid-ens-topic-retention-tests)

add_executable(${TOPIC_RETENTION_BINARY} TopicRetentionTest.cpp)
set_target_properties(${TOPIC_RETENTION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TOPIC_RETENTION_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${TOPIC_RETENTION_BINARY} COMMAND ${TOPIC_RETENTION_BINARY})

set(TOPIC_DELIVERY_BINARY euclid-ens-topic-delivery-tests)

add_executable(${TOPIC_DELIVERY_BINARY} TopicDeliveryTest.cpp)
set_target_properties(${TOPIC_DELIVERY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${TOPIC_DELIVERY_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${TOPIC_DELIVERY_BINARY} COMMAND ${TOPIC_DELIVERY_BINARY})

set(SOCKET_BIND_BINARY euclid-unix-socket-bind-tests)

add_executable(${SOCKET_BIND_BINARY} UnixSocketServerBindTest.cpp)
set_target_properties(${SOCKET_BIND_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SOCKET_BIND_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${SOCKET_BIND_BINARY} COMMAND ${SOCKET_BIND_BINARY})

set(EMM_EXPORT_IMPORT_BINARY euclid-emm-export-import-tests)

add_executable(${EMM_EXPORT_IMPORT_BINARY} EmmExportImportTest.cpp ${CMAKE_SOURCE_DIR}/modules/emm/src/ExportImport.cpp)
set_target_properties(${EMM_EXPORT_IMPORT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EMM_EXPORT_IMPORT_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/emm/include)
target_link_libraries(${EMM_EXPORT_IMPORT_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EMM_EXPORT_IMPORT_BINARY} COMMAND ${EMM_EXPORT_IMPORT_BINARY})

set(MAX_MESSAGE_LENGTH_BINARY euclid-max-message-length-tests)

add_executable(${MAX_MESSAGE_LENGTH_BINARY} MaxMessageLengthTest.cpp)
set_target_properties(${MAX_MESSAGE_LENGTH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MAX_MESSAGE_LENGTH_BINARY} PRIVATE eucliddto Boost::unit_test_framework)

add_test(NAME ${MAX_MESSAGE_LENGTH_BINARY} COMMAND ${MAX_MESSAGE_LENGTH_BINARY})

set(PERMISSION_VOCABULARY_BINARY euclid-permission-vocabulary-tests)

add_executable(${PERMISSION_VOCABULARY_BINARY} PermissionVocabularyTest.cpp)
set_target_properties(${PERMISSION_VOCABULARY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

# This test reads the module sources rather than linking them - what it checks is the text of the
# dispatch tables against Core::Permissions::All().
target_compile_definitions(${PERMISSION_VOCABULARY_BINARY} PRIVATE EUCLID_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(${PERMISSION_VOCABULARY_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${PERMISSION_VOCABULARY_BINARY} COMMAND ${PERMISSION_VOCABULARY_BINARY})

set(BUILTIN_ROLE_BINARY euclid-builtin-role-tests)

add_executable(${BUILTIN_ROLE_BINARY} BuiltinRoleTest.cpp)
set_target_properties(${BUILTIN_ROLE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${BUILTIN_ROLE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${BUILTIN_ROLE_BINARY} COMMAND ${BUILTIN_ROLE_BINARY})

set(AUTHORIZATION_BINARY euclid-authorization-tests)

add_executable(${AUTHORIZATION_BINARY} AuthorizationTest.cpp)
set_target_properties(${AUTHORIZATION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${AUTHORIZATION_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${AUTHORIZATION_BINARY} COMMAND ${AUTHORIZATION_BINARY})

set(USER_RENAME_BINARY euclid-eam-user-rename-tests)

add_executable(${USER_RENAME_BINARY} UserRenameTest.cpp)
set_target_properties(${USER_RENAME_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${USER_RENAME_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${USER_RENAME_BINARY} COMMAND ${USER_RENAME_BINARY})

set(USER_COPY_BINARY euclid-eam-user-copy-tests)

add_executable(${USER_COPY_BINARY} UserCopyTest.cpp)
set_target_properties(${USER_COPY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${USER_COPY_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${USER_COPY_BINARY} COMMAND ${USER_COPY_BINARY})

set(JOB_RUN_BINARY euclid-eap-job-run-tests)

add_executable(${JOB_RUN_BINARY} JobRunTest.cpp)
set_target_properties(${JOB_RUN_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${JOB_RUN_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${JOB_RUN_BINARY} COMMAND ${JOB_RUN_BINARY})

set(ROLE_REPOSITORY_BINARY euclid-role-repository-tests)

add_executable(${ROLE_REPOSITORY_BINARY} RoleRepositoryTest.cpp)
set_target_properties(${ROLE_REPOSITORY_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${ROLE_REPOSITORY_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${ROLE_REPOSITORY_BINARY} COMMAND ${ROLE_REPOSITORY_BINARY})

set(AUTHORIZATION_GATE_BINARY euclid-authorization-gate-tests)

add_executable(${AUTHORIZATION_GATE_BINARY} AuthorizationGateTest.cpp)
set_target_properties(${AUTHORIZATION_GATE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${AUTHORIZATION_GATE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${AUTHORIZATION_GATE_BINARY} COMMAND ${AUTHORIZATION_GATE_BINARY})

set(RESPONSE_METADATA_BINARY euclid-response-metadata-tests)

add_executable(${RESPONSE_METADATA_BINARY} ResponseMetadataTest.cpp)
set_target_properties(${RESPONSE_METADATA_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${RESPONSE_METADATA_BINARY} PRIVATE eucliddto Boost::unit_test_framework)

add_test(NAME ${RESPONSE_METADATA_BINARY} COMMAND ${RESPONSE_METADATA_BINARY})

set(APPLICATION_CLEANUP_BINARY euclid-application-cleanup-tests)

add_executable(${APPLICATION_CLEANUP_BINARY} ApplicationCleanupTest.cpp)
set_target_properties(${APPLICATION_CLEANUP_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${APPLICATION_CLEANUP_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include)
target_link_libraries(${APPLICATION_CLEANUP_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${APPLICATION_CLEANUP_BINARY} COMMAND ${APPLICATION_CLEANUP_BINARY})

set(BACKUP_RETENTION_BINARY euclid-backup-retention-tests)

add_executable(${BACKUP_RETENTION_BINARY} BackupRetentionTest.cpp)
set_target_properties(${BACKUP_RETENTION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${BACKUP_RETENTION_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/emm/include)
target_link_libraries(${BACKUP_RETENTION_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${BACKUP_RETENTION_BINARY} COMMAND ${BACKUP_RETENTION_BINARY})

set(OBJECT_FILE_CHECK_BINARY euclid-object-file-check-tests)

add_executable(${OBJECT_FILE_CHECK_BINARY} ObjectFileCheckTest.cpp)
set_target_properties(${OBJECT_FILE_CHECK_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${OBJECT_FILE_CHECK_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${OBJECT_FILE_CHECK_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${OBJECT_FILE_CHECK_BINARY} COMMAND ${OBJECT_FILE_CHECK_BINARY})

set(EGRESS_PERMITS_BINARY euclid-egress-permits-tests)

add_executable(${EGRESS_PERMITS_BINARY} EgressPermitsTest.cpp)
set_target_properties(${EGRESS_PERMITS_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EGRESS_PERMITS_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eap/include)
target_link_libraries(${EGRESS_PERMITS_BINARY} PRIVATE Boost::unit_test_framework)

add_test(NAME ${EGRESS_PERMITS_BINARY} COMMAND ${EGRESS_PERMITS_BINARY})

set(EGRESS_STORE_BINARY euclid-egress-store-tests)

add_executable(${EGRESS_STORE_BINARY} EgressStoreTest.cpp)
set_target_properties(${EGRESS_STORE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EGRESS_STORE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eap/include)
target_link_libraries(${EGRESS_STORE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${EGRESS_STORE_BINARY} COMMAND ${EGRESS_STORE_BINARY})

set(SYSTEM_LOAD_BINARY euclid-system-load-tests)

add_executable(${SYSTEM_LOAD_BINARY} SystemLoadTest.cpp)
set_target_properties(${SYSTEM_LOAD_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SYSTEM_LOAD_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${SYSTEM_LOAD_BINARY} COMMAND ${SYSTEM_LOAD_BINARY})

set(SEND_MESSAGE_BATCH_BINARY euclid-send-message-batch-tests)

add_executable(${SEND_MESSAGE_BATCH_BINARY} SendMessageBatchTest.cpp)
set_target_properties(${SEND_MESSAGE_BATCH_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SEND_MESSAGE_BATCH_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${SEND_MESSAGE_BATCH_BINARY} COMMAND ${SEND_MESSAGE_BATCH_BINARY})

set(CRON_RELEASE_BINARY euclid-cron-release-tests)

add_executable(${CRON_RELEASE_BINARY} CronReleaseTest.cpp)
set_target_properties(${CRON_RELEASE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${CRON_RELEASE_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${CRON_RELEASE_BINARY} COMMAND ${CRON_RELEASE_BINARY})

# The per-instance cgroups of docs/resource-limits.md - Core::Cgroup, in core because euclid-wrk
# makes them and does not link eucliddb. The tree is exercised against a temporary directory.
set(CGROUP_BINARY euclid-cgroup-tests)

add_executable(${CGROUP_BINARY} CgroupTest.cpp)
set_target_properties(${CGROUP_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${CGROUP_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${CGROUP_BINARY} COMMAND ${CGROUP_BINARY})

set(DESCRIBED_JSON_BINARY euclid-described-json-tests)

add_executable(${DESCRIBED_JSON_BINARY} DescribedJsonTest.cpp)
set_target_properties(${DESCRIBED_JSON_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${DESCRIBED_JSON_BINARY} PRIVATE eucliddto euclidcore Boost::unit_test_framework)

add_test(NAME ${DESCRIBED_JSON_BINARY} COMMAND ${DESCRIBED_JSON_BINARY})

set(LOG_TAIL_BINARY euclid-application-log-tail-tests)

add_executable(${LOG_TAIL_BINARY} ApplicationLogTailTest.cpp)
set_target_properties(${LOG_TAIL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${LOG_TAIL_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${LOG_TAIL_BINARY} COMMAND ${LOG_TAIL_BINARY})

# The gateway's log hub and the worker's log streamer, compiled in from main/ and worker/ - both
# executables' own sources - and exercised against each other without sockets.
set(LOG_HUB_BINARY euclid-gateway-log-hub-tests)

add_executable(${LOG_HUB_BINARY} GatewayLogHubTest.cpp ${CMAKE_SOURCE_DIR}/main/src/GatewayLogHub.cpp
        ${CMAKE_SOURCE_DIR}/worker/src/WorkerLogStream.cpp)
set_target_properties(${LOG_HUB_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${LOG_HUB_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/main/include ${CMAKE_SOURCE_DIR}/worker/include)
target_link_libraries(${LOG_HUB_BINARY} PRIVATE euclidclient eucliddb euclidcore Boost::unit_test_framework OpenSSL::SSL OpenSSL::Crypto)

add_test(NAME ${LOG_HUB_BINARY} COMMAND ${LOG_HUB_BINARY})

set(WS_CLIENT_BINARY euclid-ws-client-tests)

add_executable(${WS_CLIENT_BINARY} WsClientTest.cpp)
set_target_properties(${WS_CLIENT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${WS_CLIENT_BINARY} PRIVATE euclidclient euclidcore Boost::unit_test_framework OpenSSL::SSL OpenSSL::Crypto)

add_test(NAME ${WS_CLIENT_BINARY} COMMAND ${WS_CLIENT_BINARY})

# The SMTP client EMAIL subscriptions send through, against a scripted server on loopback.
set(SMTP_CLIENT_BINARY euclid-smtp-client-tests)

add_executable(${SMTP_CLIENT_BINARY} SmtpClientTest.cpp)
set_target_properties(${SMTP_CLIENT_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${SMTP_CLIENT_BINARY} PRIVATE euclidcore Boost::unit_test_framework)

add_test(NAME ${SMTP_CLIENT_BINARY} COMMAND ${SMTP_CLIENT_BINARY})

# ENS's email outbox: queueing on publish, and sending, failing and retrying what is queued.
set(ENS_EMAIL_BINARY euclid-ens-email-tests)

add_executable(${ENS_EMAIL_BINARY} EnsEmailTest.cpp ${CMAKE_SOURCE_DIR}/modules/ens/src/EnsEmail.cpp ${CMAKE_SOURCE_DIR}/modules/ens/src/SubscriptionFilter.cpp)
set_target_properties(${ENS_EMAIL_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ENS_EMAIL_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/ens/include)
target_link_libraries(${ENS_EMAIL_BINARY} PRIVATE eucliddb Boost::unit_test_framework Boost::thread)

add_test(NAME ${ENS_EMAIL_BINARY} COMMAND ${ENS_EMAIL_BINARY})

# Which messages a subscription's attribute filter lets through.
set(ENS_FILTER_BINARY euclid-ens-subscription-filter-tests)

add_executable(${ENS_FILTER_BINARY} EnsSubscriptionFilterTest.cpp ${CMAKE_SOURCE_DIR}/modules/ens/src/SubscriptionFilter.cpp)
set_target_properties(${ENS_FILTER_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ENS_FILTER_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/ens/include)
target_link_libraries(${ENS_FILTER_BINARY} PRIVATE eucliddto Boost::unit_test_framework Boost::thread)

add_test(NAME ${ENS_FILTER_BINARY} COMMAND ${ENS_FILTER_BINARY})

# What a publish delivers to a topic's queue subscriptions, by their status and filter.
set(ENS_SUBSCRIPTION_BINARY euclid-ens-subscription-delivery-tests)

add_executable(${ENS_SUBSCRIPTION_BINARY} EnsSubscriptionDeliveryTest.cpp ${CMAKE_SOURCE_DIR}/modules/ens/src/EnsServer.cpp
        ${CMAKE_SOURCE_DIR}/modules/ens/src/EnsEmail.cpp ${CMAKE_SOURCE_DIR}/modules/ens/src/SubscriptionFilter.cpp
        ${CMAKE_SOURCE_DIR}/modules/ens/src/BucketDelivery.cpp)
set_target_properties(${ENS_SUBSCRIPTION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ENS_SUBSCRIPTION_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/ens/include)
target_link_libraries(${ENS_SUBSCRIPTION_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ENS_SUBSCRIPTION_BINARY} COMMAND ${ENS_SUBSCRIPTION_BINARY})

# Topic messages stored as objects in a subscribed bucket.
set(ESM_TOPIC_MESSAGE_BINARY euclid-esm-topic-message-tests)

add_executable(${ESM_TOPIC_MESSAGE_BINARY} EsmTopicMessageTest.cpp ${CMAKE_SOURCE_DIR}/modules/esm/src/EsmServer.cpp)
set_target_properties(${ESM_TOPIC_MESSAGE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${ESM_TOPIC_MESSAGE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/esm/include)
target_link_libraries(${ESM_TOPIC_MESSAGE_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${ESM_TOPIC_MESSAGE_BINARY} COMMAND ${ESM_TOPIC_MESSAGE_BINARY})

# The emailed code a new user's first login asks for. BasicAuthenticator and euclidtransfer because
# they check passwords too, and must not be a way around it.
set(EAM_VERIFICATION_BINARY euclid-eam-email-verification-tests)

add_executable(${EAM_VERIFICATION_BINARY} EamEmailVerificationTest.cpp ${CMAKE_SOURCE_DIR}/modules/eam/src/EamServer.cpp
        ${CMAKE_SOURCE_DIR}/modules/eam/src/EmailVerification.cpp ${CMAKE_SOURCE_DIR}/modules/eag/src/BasicAuthenticator.cpp)
set_target_properties(${EAM_VERIFICATION_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EAM_VERIFICATION_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eam/include ${CMAKE_SOURCE_DIR}/modules/eag/include)
target_link_libraries(${EAM_VERIFICATION_BINARY} PRIVATE euclidtransfer eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${EAM_VERIFICATION_BINARY} COMMAND ${EAM_VERIFICATION_BINARY})

set(EAM_GROUP_UPDATE_BINARY euclid-eam-user-group-update-tests)

add_executable(${EAM_GROUP_UPDATE_BINARY} EamUserGroupUpdateTest.cpp ${CMAKE_SOURCE_DIR}/modules/eam/src/EamServer.cpp
        ${CMAKE_SOURCE_DIR}/modules/eam/src/EmailVerification.cpp)
set_target_properties(${EAM_GROUP_UPDATE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(${EAM_GROUP_UPDATE_BINARY} PRIVATE ${CMAKE_SOURCE_DIR}/modules/eam/include)
target_link_libraries(${EAM_GROUP_UPDATE_BINARY} PRIVATE eucliddto Boost::thread Boost::unit_test_framework)

add_test(NAME ${EAM_GROUP_UPDATE_BINARY} COMMAND ${EAM_GROUP_UPDATE_BINARY})

# What a module's instances are judged against - EMD is meant to be down on MongoDB.
set(MODULE_DESIRED_STATE_BINARY euclid-module-desired-state-tests)

add_executable(${MODULE_DESIRED_STATE_BINARY} ModuleDesiredStateTest.cpp)
set_target_properties(${MODULE_DESIRED_STATE_BINARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_link_libraries(${MODULE_DESIRED_STATE_BINARY} PRIVATE eucliddb Boost::unit_test_framework)

add_test(NAME ${MODULE_DESIRED_STATE_BINARY} COMMAND ${MODULE_DESIRED_STATE_BINARY})
