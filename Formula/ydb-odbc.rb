require "#{Tap.fetch("ydb-platform/ydb-cpp-sdk").path}/packaging/homebrew/build"

class YdbOdbc < Formula
  include YdbHomebrewBuild

  desc "ODBC driver for YDB"
  depends_on "libiodbc"

  def install
    iodbc = Formula["libiodbc"].opt_prefix
    configure "-DYDB_SDK_ODBC=ON", "-DODBC_CONFIG=#{iodbc}/bin/iodbc-config",
              "-DODBC_INCLUDE_DIR=#{iodbc}/include", "-DODBC_LIBRARY=#{iodbc}/lib/libiodbc.dylib",
              "-DYDB_ODBCINST_LIBRARY=#{iodbc}/lib/libiodbcinst.a",
              "-DYDB_ODBC_INSTALL_LIBDIR=lib/ydb-odbc"
    build_target "ydb-odbc"
    system "cmake", "--install", "build", "--component", "ydb-odbc"
    pkgshare.install "odbc/packaging/smoke.cpp"
  end

  test do
    iodbc = Formula["libiodbc"].opt_prefix
    system ENV.cxx, "-std=c++20", "-I#{iodbc}/include", pkgshare/"smoke.cpp",
           iodbc/"lib/libiodbc.dylib", "-o", "smoke"
    system "./smoke", "Driver=#{lib}/ydb-odbc/libydb-odbc.dylib;Endpoint=grpc://localhost:2136;Database=/local", "--load-only"
  end
end
