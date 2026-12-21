require "#{Tap.fetch("ydb-platform/ydb-cpp-sdk").path}/packaging/homebrew/build"

class YdbCppIam < Formula
  include YdbHomebrewPlugin

  desc "IAM plugin for the YDB C++ SDK"

  test do
    assert_equal 1, lib.glob("*/lib#{name}.a").size
  end
end
