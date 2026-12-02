class YdbOdbc < Formula
  desc "ODBC driver for YDB"
  homepage "https://ydb.tech/"
  license "Apache-2.0"
  head "https://github.com/ydb-platform/ydb-cpp-sdk.git", branch: "main"

  depends_on "cmake" => :build
  depends_on "ninja" => :build
  depends_on "pkgconf" => :build
  depends_on "python@3.14" => :build
  depends_on "ragel" => :build
  depends_on arch: :arm64
  depends_on "libidn"
  depends_on "libiodbc"
  depends_on :macos
  depends_on "openssl@3"

  def install
    iodbc = Formula["libiodbc"]
    idn = Formula["libidn"]
    python = Formula["python@3.14"]
    openssl = Formula["openssl@3"]

    # The SDK uses CPM to fetch its pinned dependencies.
    system "cmake", "-S", ".", "-B", "build", "-G", "Ninja", *std_cmake_args(install_prefix: opt_prefix),
           "-DHOMEBREW_ALLOW_FETCHCONTENT=ON", "-DCPM_SOURCE_CACHE=#{buildpath}/.cpm",
           "-DYDB_SDK_ODBC=ON", "-DYDB_SDK_EXAMPLES=OFF",
           "-DPython3_EXECUTABLE=#{python.opt_bin}/python3.14",
           "-DODBC_CONFIG=#{iodbc.opt_bin}/iodbc-config", "-DODBC_INCLUDE_DIR=#{iodbc.opt_include}",
           "-DODBC_LIBRARY=#{iodbc.opt_lib}/libiodbc.dylib",
           "-DYDB_ODBCINST_LIBRARY=#{iodbc.opt_lib}/libiodbcinst.dylib",
           "-DIDN_INCLUDE_DIR=#{idn.opt_include}", "-DIDN_LIBRARIES=#{idn.opt_lib}/libidn.dylib",
           "-DOPENSSL_ROOT_DIR=#{openssl.opt_prefix}"
    system "cmake", "--build", "build", "--target", "ydb-odbc", "--parallel", ENV.make_jobs.to_s

    # DESTDIR skips the standalone installer's system-wide iODBC registration.
    stage = buildpath/"stage"
    system "cmake", "-E", "env", "DESTDIR=#{stage}",
           "cmake", "--install", "build", "--prefix", "/", "--component", "ydb-odbc"
    driver = stage/"lib/libydb-odbc.dylib"
    system "codesign", "--force", "--sign", "-", driver
    lib.install driver
    pkgshare.install stage/"share/ydb-odbc/odbcinst.ini", "odbc/packaging/smoke.cpp"
  end

  def caveats
    <<~EOS
      Set Driver=#{opt_lib}/libydb-odbc.dylib in your iODBC connection string.
    EOS
  end

  test do
    iodbc = Formula["libiodbc"]
    system ENV.cxx, "-std=c++20", "-I#{iodbc.opt_include}", pkgshare/"smoke.cpp",
           iodbc.opt_lib/"libiodbc.dylib", "-o", "odbc-smoke"
    system "./odbc-smoke", "Driver=#{opt_lib}/libydb-odbc.dylib;Endpoint=grpc://localhost:2136;" \
                           "Database=/local;AuthMode=Anonymous"
  end
end
