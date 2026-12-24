require "#{Tap.fetch("ydb-platform/ydb-cpp-sdk").path}/packaging/homebrew/build"

class YdbCppSdk < Formula
  include YdbHomebrewSdk

  desc "C++ SDK for YDB"
  keg_only "bundles pinned dependencies used by its CMake package"

  stable do
    depends_on "cmake" => :test
    depends_on "ninja" => :test
  end

  def install
    if build.head?
      configure "-DYDB_SDK_INSTALL=ON", "-DYDB_SDK_ENABLE_OTEL_METRICS=ON", "-DYDB_SDK_ENABLE_OTEL_TRACE=ON"
      build_target "all"
      system "cmake", "--install", "build"
    else
      prefix.install "bin", "cmake", "include", "lib", "share"
    end

    pkgshare.mkpath
    (pkgshare/"revision").write sdk_revision

    # Keep CMake exports in the SDK, but require a matching plugin keg for each archive.
    %w[iam otel-metrics otel-tracing].each do |component|
      plugin = "ydb-cpp-#{component}"
      archive = "lib#{plugin}.a"
      if build.head?
        # Reuse the archives built with the SDK until Homebrew clears its cache.
        (pkgshare/"#{archive}.sha256").write (lib/archive).sha256
        plugin_cache.install lib/archive
      else
        (lib/archive).unlink
      end
      inreplace lib/"cmake/ydb-cpp-sdk/release/ydb-cpp-sdk-#{component}-targets-release.cmake",
                "${_IMPORT_PREFIX}/lib/#{archive}", "#{HOMEBREW_PREFIX}/opt/#{plugin}/lib/#{sdk_revision}/#{archive}"
    end
  end

  def caveats
    <<~EOS
      Set CMAKE_PREFIX_PATH to find the SDK and its Homebrew dependencies:
        cmake -S . -B build -DCMAKE_PREFIX_PATH="#{sdk_prefix_path}"
    EOS
  end

  test do
    ENV.delete "CPATH"
    (testpath/"CMakeLists.txt").write <<~CMAKE
      cmake_minimum_required(VERSION 3.22)
      project(consumer)
      find_package(ydb-cpp-sdk REQUIRED CONFIG COMPONENTS Driver)
      add_executable(consumer main.cpp)
      target_compile_features(consumer PRIVATE cxx_std_20)
      target_link_libraries(consumer PRIVATE YDB-CPP-SDK::Driver)
    CMAKE
    (testpath/"main.cpp").write <<~CPP
      #include <ydb-cpp-sdk/client/driver/driver.h>
      int main() { NYdb::TDriverConfig config; }
    CPP
    system "cmake", "-S", ".", "-B", "build", "-G", "Ninja",
           "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_PREFIX_PATH=#{sdk_prefix_path}"
    system "cmake", "--build", "build"
    system "./build/consumer"
  end

  private

  def sdk_prefix_path
    [opt_prefix, *dependency_prefixes].join(";")
  end
end
