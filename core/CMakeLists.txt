set(LIBRARY euclidcore)
set(SOURCES src/LogStream.cpp src/Configuration.cpp src/SystemUtils.cpp src/HttpUtils.cpp src/UuidUtils.cpp
        src/DateTimeUtils.cpp src/PasswordUtils.cpp src/JwtUtils.cpp src/UnixSocketServer.cpp
        src/HttpActionServer.cpp src/CronExpression.cpp src/Scheduler.cpp src/CryptoUtils.cpp src/CertificateUtils.cpp src/TlsTrust.cpp src/SigV4.cpp
        src/HttpSignature.cpp src/Permissions.cpp src/BuiltinRoles.cpp
        src/ModuleClient.cpp src/ArtifactFetcher.cpp src/ApplicationLaunch.cpp src/ApplicationLogTail.cpp src/Cgroup.cpp src/WindowsProcess.cpp
        src/ContentTypeUtils.cpp src/DirUtils.cpp src/ObjectCipher.cpp src/Federation.cpp src/OidcClient.cpp src/SamlProvider.cpp src/Totp.cpp src/WebClient.cpp src/SmtpClient.cpp include/euclid/core/ErnUtils.h src/monitoring/MonitoringCollector.cpp
        src/monitoring/MetricsPusher.cpp src/monitoring/ProcessUsage.cpp src/ZipUtils.cpp src/ArchiveZip.cpp src/WsFrame.cpp src/EventPusher.cpp)

add_library(${LIBRARY} STATIC ${SOURCES})
set_target_properties(${LIBRARY} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(${LIBRARY} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(${LIBRARY} SYSTEM PRIVATE ${CMAKE_BINARY_DIR}/vcpkg_installed/x64-linux/include)
target_link_libraries(${LIBRARY} PUBLIC Boost::boost Boost::json Boost::log Boost::log_setup
        PRIVATE OpenSSL::SSL OpenSSL::Crypto Boost::thread Boost::process Boost::date_time Boost::url Boost::chrono
        LibArchive::LibArchive unofficial::libmagic::libmagic jwt-cpp::jwt-cpp
        LibXml2::LibXml2 ZLIB::ZLIB unofficial::xmlsec::xmlsec1 unofficial::xmlsec::xmlsec1-openssl)

if (WIN32)
    # Pdh provides the performance counter API (PdhOpenQuery/PdhAddEnglishCounter/...) that
    # SystemUtils::ReadProcessorQueueLength() reads "\System\Processor Queue Length" through - the
    # Windows stand-in for a load average, and the one figure EMO collects that has no Win32 call.
    # Psapi provides GetProcessMemoryInfo() for SystemUtils::ReadMemoryUsage().
    # Iphlpapi provides GetAdaptersAddresses() for SystemUtils::GetLocalAddresses().
    # Crypt32 provides CertOpenSystemStoreW/CertEnumCertificatesInStore, through which
    # Tls::UseSystemTrustStore() gives OpenSSL the Windows root store.
    target_link_libraries(${LIBRARY} PRIVATE Pdh Psapi Iphlpapi Crypt32)
endif ()
