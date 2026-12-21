require "#{Tap.fetch("ydb-platform/ydb-cpp-sdk").path}/packaging/homebrew/build"

class YdbCppOtelMetrics < Formula
  include YdbHomebrewPlugin

  desc "OpenTelemetry metrics plugin for the YDB C++ SDK"

  test do
    assert_equal 1, lib.glob("*/lib#{name}.a").size
  end
end
