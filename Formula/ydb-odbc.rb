require "#{Tap.fetch("ydb-platform/ydb-cpp-sdk").path}/packaging/homebrew/build"

class YdbOdbc < Formula
  include YdbHomebrewBuild
  YdbHomebrewBuild.use_release(self, "ydb-odbc")

  desc "ODBC driver for YDB"
  depends_on "libiodbc"

  def install
    unless build.head?
      # The driver loads the bundled libidn via @loader_path.
      (lib/"ydb-odbc").install Dir["*"]
      return
    end

    iodbc = Formula["libiodbc"].opt_prefix
    configure "-DYDB_SDK_ODBC=ON", "-DODBC_CONFIG=#{iodbc}/bin/iodbc-config",
              "-DODBC_INCLUDE_DIR=#{iodbc}/include", "-DODBC_LIBRARY=#{iodbc}/lib/libiodbc.dylib",
              "-DYDB_ODBCINST_LIBRARY=#{iodbc}/lib/libiodbcinst.a",
              "-DYDB_ODBC_INSTALL_LIBDIR=lib/ydb-odbc"
    build_target "ydb-odbc"
    system "cmake", "--install", "build", "--component", "ydb-odbc"
  end

  def caveats
    "Use Driver=#{opt_lib}/ydb-odbc/libydb-odbc.dylib in your iODBC connection string."
  end

  test do
    iodbc = Formula["libiodbc"].opt_prefix
    smoke = Tap.fetch("ydb-platform/ydb-cpp-sdk").path/"odbc/packaging/smoke.cpp"
    system ENV.cxx, "-std=c++20", "-I#{iodbc}/include", smoke,
           iodbc/"lib/libiodbc.dylib", "-o", "smoke"
    system "./smoke", "Driver=#{lib}/ydb-odbc/libydb-odbc.dylib;Endpoint=grpc://localhost:2136;Database=/local", "--load-only"
  end
end
