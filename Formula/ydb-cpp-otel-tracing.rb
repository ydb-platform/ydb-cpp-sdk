require "#{Tap.fetch("ydb-platform/ydb-cpp-sdk").path}/packaging/homebrew/build"

class YdbCppOtelTracing < Formula
  include YdbHomebrewPlugin

  desc "OpenTelemetry tracing plugin for the YDB C++ SDK"

  test do
    assert_equal 1, lib.glob("*/lib#{name}.a").size
  end
end
