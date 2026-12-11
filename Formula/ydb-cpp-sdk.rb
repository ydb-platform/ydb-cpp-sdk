class YdbCppSdk < Formula
  desc "C++ SDK for YDB"
  homepage "https://ydb.tech/"
  license "Apache-2.0"
  head "https://github.com/ydb-platform/ydb-cpp-sdk.git", branch: "main"

  keg_only "bundles pinned dependencies used by its CMake package"

  depends_on "cmake" => [:build, :test]
  depends_on "ninja" => [:build, :test]
  depends_on "python@3.14" => :build
  depends_on "ragel" => :build
  depends_on "yasm" => :build
  depends_on arch: :arm64
  depends_on "libidn"
  depends_on "libidn2"
  depends_on "libnghttp2"
  depends_on :macos
  depends_on "openssl@3"

  def install
    system "cmake", "-S", ".", "-B", "build", "-G", "Ninja", *std_cmake_args,
           "-DHOMEBREW_ALLOW_FETCHCONTENT=ON", "-DCPM_SOURCE_CACHE=#{buildpath}/.cpm",
           "-DCMAKE_PREFIX_PATH=#{dependency_prefixes.join(";")}", "-DCURL_USE_PKGCONFIG=OFF",
           "-DPython3_EXECUTABLE=#{Formula["python@3.14"].opt_bin}/python3.14",
           "-DYDB_SDK_INSTALL=ON", "-DYDB_SDK_EXAMPLES=OFF",
           "-DYDB_SDK_ENABLE_OTEL_METRICS=ON", "-DYDB_SDK_ENABLE_OTEL_TRACE=ON"
    system "cmake", "--build", "build", "--parallel", ENV.make_jobs.to_s
    system "cmake", "--install", "build"
    pkgshare.install "tests/deb_package/test_project" => "consumer"
  end

  def caveats
    <<~EOS
      Set CMAKE_PREFIX_PATH to find the SDK and its Homebrew dependencies:
        cmake -S . -B build -DCMAKE_PREFIX_PATH="#{sdk_prefix_path}"
    EOS
  end

  test do
    # Keep Homebrew's SDK C headers from shadowing the libc++ wrappers.
    ENV.delete "CPATH"
    system "cmake", "-S", pkgshare/"consumer", "-B", "build", "-G", "Ninja",
           "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_PREFIX_PATH=#{sdk_prefix_path}", "-DYDB_TEST_BUNDLED_OTEL=ON"
    system "cmake", "--build", "build"
    system "./build/test_app"
  end

  private

  def dependency_prefixes
    %w[libidn libidn2 libnghttp2 openssl@3].map { |dependency| Formula[dependency].opt_prefix }
  end

  def sdk_prefix_path
    [opt_prefix, *dependency_prefixes].join(";")
  end
end
