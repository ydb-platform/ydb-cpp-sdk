module YdbHomebrewBuild
  def self.included(formula)
    formula.class_eval do
      homepage "https://ydb.tech/"
      license "Apache-2.0"
      head "https://github.com/ydb-platform/ydb-cpp-sdk.git", branch: "main"

      depends_on arch: :arm64
      depends_on "libidn"
      depends_on "libidn2"
      depends_on "libnghttp2"
      depends_on "openssl@3"
    end

    formula.head do
      depends_on :macos
      depends_on "cmake" => [:build, :test]
      depends_on "ninja" => [:build, :test]
      depends_on "python@3.14" => :build
      depends_on "ragel" => :build
      depends_on "yasm" => :build
    end
  end

  def dependency_prefixes
    %w[libidn libidn2 libnghttp2 openssl@3].map { |dependency| Formula[dependency].opt_prefix }
  end

  def configure(*args)
    system "cmake", "-S", ".", "-B", "build", "-G", "Ninja", *std_cmake_args,
           "-DHOMEBREW_ALLOW_FETCHCONTENT=ON", "-DCPM_SOURCE_CACHE=#{buildpath}/.cpm",
           "-DCMAKE_PREFIX_PATH=#{dependency_prefixes.join(";")}", "-DCURL_USE_PKGCONFIG=OFF",
           "-DPython3_EXECUTABLE=#{Formula["python@3.14"].opt_bin}/python3.14",
           "-DYDB_SDK_EXAMPLES=OFF", *args
  end

  def plugin_cache
    HOMEBREW_CACHE/"ydb-cpp-sdk"/version.commit
  end

  def build_target(target)
    system "cmake", "--build", "build", "--parallel", ENV.make_jobs.to_s, "--target", target
  end
end

module YdbHomebrewSdk
  # The SDK and all three plugin formulae use the same release archive.
  RELEASE_VERSION = "3.31.0"
  RELEASE_SHA256 = "6b361fa6883234a5d9943d06f959fb4dd8680eb9b05868b55da32656b0459f29"

  def self.included(formula)
    formula.include YdbHomebrewBuild
    formula.stable do
      url "https://github.com/ydb-platform/ydb-cpp-sdk/releases/download/v#{RELEASE_VERSION}/ydb-cpp-sdk-#{RELEASE_VERSION}-macos-arm64.tar.gz"
      version RELEASE_VERSION
      sha256 RELEASE_SHA256
      depends_on macos: :tahoe
    end
  end

  def sdk_revision
    build.head? ? version.commit : RELEASE_SHA256
  end
end

module YdbHomebrewPlugin
  def self.included(formula)
    formula.include YdbHomebrewSdk
    formula.depends_on "ydb-platform/ydb-cpp-sdk/ydb-cpp-sdk"
    formula.keg_only "loaded by the SDK's CMake package"
  end

  def install
    sdk = Formula["ydb-platform/ydb-cpp-sdk/ydb-cpp-sdk"]
    revision = sdk.opt_pkgshare/"revision"
    unless revision.file? && revision.read.strip == sdk_revision
      odie "Install the matching ydb-cpp-sdk#{build.head? ? " --HEAD" : ""} first"
    end

    archive = "lib#{name}.a"
    unless build.head?
      (lib/sdk_revision).install "lib/#{archive}"
      return
    end

    cached = plugin_cache/archive
    if cached.file? && cached.sha256 == (sdk.opt_pkgshare/"#{archive}.sha256").read.strip
      (lib/version.commit).install cached
    else
      configure "-DYDB_SDK_INSTALL=ON", "-DYDB_SDK_ENABLE_OTEL_METRICS=ON", "-DYDB_SDK_ENABLE_OTEL_TRACE=ON"
      build_target name
      (lib/version.commit).install "build/#{archive}"
    end
  end
end
