# Doxygen 1.9 drops NYdb from compact inline namespaces and keeps V3
# in nested declarations. Expose both forms under their public names.
{
    sub(/namespace NYdb::inline V3/, "namespace NYdb")
    if (in_ydb && /^inline namespace V3 [{]$/) {
        depth = 1
        $0 = ""
    } else if (depth) {
        code = $0
        sub(/\/\/.*/, "", code)
        depth += gsub(/[{]/, "", code)
        depth -= gsub(/[}]/, "", code)
        if (!depth) sub(/[}]/, "")
    }
    in_ydb = /^namespace NYdb [{]$/
    # Doxygen 1.9 carries IExtension's private access into NSdkStats.
    if (/^class IExtension [{]$/) extension = 1
    if (extension && /^};$/) {
        $0 = "public: };"
        extension = 0
    }
    print
}
