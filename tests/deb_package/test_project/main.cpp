#include <ydb-cpp-sdk/client/driver/driver.h>
#include <ydb-cpp-sdk/client/iam/iam.h>
#include <ydb-cpp-sdk/client/resources/ydb_ca.h>
#include <google/api/http.pb.h>

#include <iostream>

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

    if (NYdb::GetRootCertificate().find("-----BEGIN CERTIFICATE-----") == std::string::npos) {
        std::cerr << "The installed SDK has no embedded root certificate." << std::endl;
        return 1;
    }

    auto config = NYdb::TDriverConfig()
        .SetEndpoint("localhost:2136")
        .SetDatabase("/local")
        .SetCredentialsProviderFactory(NYdb::CreateIamCredentialsProviderFactory({}));

    std::cout << "Successfully instantiated driver configuration with IAM credentials provider." << std::endl;
    return 0;
}
