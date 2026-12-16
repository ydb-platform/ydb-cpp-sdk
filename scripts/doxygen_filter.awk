# Doxygen 1.9 drops the outer namespace from compact inline namespaces and keeps V3
# in nested declarations. Expose both forms under their public names.
{
    if (/^namespace /) sub(/::inline V3/, "")
    if (after_namespace && /^inline namespace V3 [{]$/) {
        depth = 1
        $0 = ""
    } else if (depth) {
        code = $0
        sub(/\/\/.*/, "", code)
        depth += gsub(/[{]/, "", code)
        depth -= gsub(/[}]/, "", code)
        if (!depth) sub(/[}]/, "")
    }
    after_namespace = /^namespace [[:alnum:]_]+ [{]$/
    # Doxygen 1.9 carries IExtension's private access into NSdkStats.
    if (/^class IExtension [{]$/) extension = 1
    if (extension && /^};$/) {
        $0 = "public: };"
        extension = 0
    }
    print
}
