#!/bin/sh
set -eu

if [ "$3" = / ]; then
    /Library/ODBC/YDB/ydb-odbc-register-macos /Library/ODBC/YDB/libydb-odbc.dylib
fi
