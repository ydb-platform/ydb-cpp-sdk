# The two retry headers use sentence punctuation between list items.
FILENAME ~ /\/retry_policy\.h$/ && /^\/\/! - / { sub(/[;.]$/, "") }

FILENAME ~ /\/driver\.h$/ && /^[[:space:]]*\/\/! / {
    # Protect the build info placeholders from the HTML parser.
    sub(/';'/, "`;`")
    sub(/<name>\/<X>\.<Y>\.<Z>$/, "`&` @n")
    if (/!   .* chars:/) $0 = $0 " @n"

    # Otherwise the indented "- if false" starts a list that absorbs the
    # remaining TCP parameters and their notes.
    if (/! (enable|idle|count|interval) +- /) {
        sub(/! /, "! @param ")
        sub(/ +- /, " ")
    }
    sub(/! +- if false/, "! @n if false")
    sub(/! NOTE: /, "! @note ")
    sub(/! default: /, "! @n Default: ")
}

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
