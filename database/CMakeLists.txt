set(LIBRARY eucliddb)
set(SOURCES src/Database.cpp src/Collection.cpp src/PeriodicClaim.cpp src/BackgroundIndex.cpp src/EventBus.cpp src/ChangeWaiters.cpp src/MatchType.cpp src/BackgroundWork.cpp src/AuditWriter.cpp src/entity/ead/AuditEvent.cpp src/repository/ead/MongoEadRepository.cpp src/entity/com/Variant.cpp src/entity/emm/Module.cpp src/entity/eqs/QueueAttribute.cpp
        src/entity/eqs/RedrivePolicy.cpp src/entity/eqs/Queue.cpp src/entity/eqs/Message.cpp
        src/entity/eqs/PriorityWeights.cpp src/repository/emm/MongoEmmRepository.cpp src/entity/ens/Message.cpp
        src/repository/eqs/MongoEqsRepository.cpp src/entity/eam/User.cpp src/entity/eam/UserGroup.cpp
        src/entity/eam/Account.cpp src/entity/eam/Namespace.cpp src/entity/eam/Role.cpp src/entity/eam/Grant.cpp src/entity/eam/EmailVerification.cpp src/Authorization.cpp src/repository/eam/MongoEamRepository.cpp
        src/entity/emo/MonitoringData.cpp src/entity/emo/Dashboard.cpp src/entity/emo/Alert.cpp src/repository/emo/MongoEmoRepository.cpp src/entity/esm/Bucket.cpp
        src/entity/esm/Object.cpp src/entity/esm/Subscription.cpp src/entity/esm/PurgeJob.cpp src/entity/esm/CopyJob.cpp
        src/repository/esm/MongoEsmRepository.cpp
        src/entity/ens/Topic.cpp src/entity/ens/Subscription.cpp src/entity/ens/Email.cpp src/repository/ens/MongoEnsRepository.cpp
        src/repository/ekm/MongoEkmRepository.cpp src/entity/ekm/Key.cpp src/entity/ekm/Certificate.cpp
        src/entity/ets/TransferServer.cpp src/repository/ets/MongoEtsRepository.cpp
        src/entity/eag/Route.cpp src/entity/eag/SourceRange.cpp src/repository/eag/MongoEagRepository.cpp
        src/entity/ess/Secret.cpp src/repository/ess/MongoEssRepository.cpp
        src/entity/ekv/Value.cpp src/entity/ekv/Table.cpp src/entity/ekv/Item.cpp
        src/entity/ekv/SortCondition.cpp src/repository/ekv/MongoEkvRepository.cpp src/entity/eds/HostedZone.cpp src/entity/eds/Record.cpp
        src/repository/eds/MongoEdsRepository.cpp src/emd/DocumentStore.cpp src/emd/RemoteDocumentStore.cpp
        src/entity/eap/Application.cpp src/entity/eap/ApplicationIdentity.cpp src/entity/eap/Node.cpp src/entity/eap/JobRun.cpp src/repository/eap/MongoEapRepository.cpp
        src/entity/RuntimeName.cpp)

add_library(${LIBRARY} STATIC ${SOURCES})
target_include_directories(${LIBRARY} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/../core/include)
target_link_libraries(${LIBRARY} PUBLIC euclidcore mongo::bsoncxx_static mongo::mongocxx_static Boost::boost Boost::json Boost::log
        Boost::log_setup PRIVATE OpenSSL::SSL OpenSSL::Crypto Boost::thread Boost::process Boost::date_time Boost::url
        Boost::chrono LibArchive::LibArchive unofficial::libmagic::libmagic)
