#include <ydb-cpp-sdk/client/driver/driver.h>
#include <ydb-cpp-sdk/client/iam/iam.h>
#include <ydb-cpp-sdk/client/resources/ydb_ca.h>
#include <ydb-cpp-sdk/client/topic/codecs.h>
#include <google/api/http.pb.h>

#include <iostream>

#ifdef YDB_TEST_BUNDLED_OTEL
#include <ydb-cpp-sdk/open_telemetry/trace.h>
#include <opentelemetry/trace/provider.h>
#endif

#ifdef _WIN32
#include <curl/curl.h>
#include <string_view>
#endif

int main() {
#ifdef _WIN32
    const auto* curlInfo = curl_version_info(CURLVERSION_NOW);
    auto protocol = curlInfo->protocols;
    while (*protocol && std::string_view(*protocol) != "https") {
        ++protocol;
    }
    if (!(curlInfo->features & CURL_VERSION_SSL) || !*protocol) {
        std::cerr << "The installed SDK's OTLP HTTP transport has no HTTPS support." << std::endl;
        return 1;
    }
#endif

    using NYdb::NTopic::ECodec;
    for (auto codec : {ECodec::GZIP, ECodec::ZSTD, ECodec::KAFKA_BATCH}) {
        NYdb::NTopic::TCodecMap::GetTheCodecMap().GetOrThrow(static_cast<uint32_t>(codec));
    }

    if (NYdb::GetRootCertificate().find("-----BEGIN CERTIFICATE-----") == std::string::npos) {
        std::cerr << "The installed SDK has no embedded root certificate." << std::endl;
        return 1;
    }

#ifdef YDB_TEST_BUNDLED_OTEL
    auto traceProvider = NYdb::NTrace::CreateOtelTraceProvider(
        opentelemetry::trace::Provider::GetTracerProvider());
    if (!traceProvider || !traceProvider->GetTracer("sdk-package")) {
        std::cerr << "The installed SDK failed to create an OpenTelemetry tracer." << std::endl;
        return 1;
    }
#endif

    auto config = NYdb::TDriverConfig()
        .SetEndpoint("localhost:2136")
        .SetDatabase("/local")
        .SetCredentialsProviderFactory(NYdb::CreateIamCredentialsProviderFactory({}));

    std::cout << "Successfully instantiated driver configuration with IAM credentials provider." << std::endl;
    return 0;
}
