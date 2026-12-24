require "json"

module YdbHomebrewBuild
  SDK_DEPENDENCIES = %w[libidn libidn2 libnghttp2 openssl@3].freeze

  def self.included(formula)
    formula.class_eval do
      homepage "https://ydb.tech/"
      license "Apache-2.0"
      head "https://github.com/ydb-platform/ydb-cpp-sdk.git", branch: "main"

      depends_on arch: :arm64
    end

    formula.head do
      depends_on :macos
      SDK_DEPENDENCIES.each { |dependency| depends_on dependency }
      depends_on "cmake" => [:build, :test]
      depends_on "ninja" => [:build, :test]
      depends_on "python@3.14" => :build
      depends_on "ragel" => :build
      depends_on "yasm" => :build
    end
  end

  def self.release
    @release ||= JSON.parse(File.read(File.join(__dir__, "release.json")))
  end

  def self.use_release(formula, package)
    metadata = release
    archive = metadata.fetch(package)
    formula.stable do
      url archive.fetch("url")
      version metadata.fetch("version")
      sha256 archive.fetch("sha256")
      depends_on macos: :tahoe
    end
  end

  def dependency_prefixes
    SDK_DEPENDENCIES.map { |dependency| Formula[dependency].opt_prefix }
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
  def self.included(formula)
    formula.include YdbHomebrewBuild
    YdbHomebrewBuild.use_release(formula, "ydb-cpp-sdk")
    formula.stable do
      YdbHomebrewBuild::SDK_DEPENDENCIES.each { |dependency| depends_on dependency }
    end
  end

  def sdk_revision
    build.head? ? version.commit : stable.checksum.to_s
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
