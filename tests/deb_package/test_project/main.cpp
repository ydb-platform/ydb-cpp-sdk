#include <ydb-cpp-sdk/client/driver/driver.h>
#include <ydb-cpp-sdk/client/iam/iam.h>
#include <ydb-cpp-sdk/client/resources/ydb_ca.h>
#include <google/api/http.pb.h>

#include <iostream>

int main() {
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
