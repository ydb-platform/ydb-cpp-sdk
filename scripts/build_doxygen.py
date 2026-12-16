"""Generate the SDK reference and repair Doxygen 1.9 file navigation."""

import re
import subprocess
from pathlib import Path


def fix_file_links(html):
    # The Files tree points at header pages even when the symbol is documented
    # on a namespace page. Follow the links in the header's own member list.
    for tree in html.glob("*_8h.js"):
        page = tree.with_suffix(".html")
        source = page.read_text(encoding="utf-8")
        targets = {anchor: name for name, anchor in re.findall(
            r'href="(namespace\w+\.html)#(\w+)"', source
        )}
        data = tree.read_text(encoding="utf-8")
        for anchor, name in targets.items():
            data = data.replace(f'"{page.name}#{anchor}"', f'"{name}#{anchor}"')
        tree.write_text(data, encoding="utf-8")


def fix_and_check_navigation(html):
    anchors = {}
    for page in html.glob("*.html"):
        source = page.read_text(encoding="utf-8")
        anchors[page.name] = set(re.findall(r'(?:id|name)="([^"]+)"', source))
        if 'href="#nested-classes"' in source and "nested-classes" not in anchors[page.name]:
            # Doxygen lists a Classes section even if all nested types are private.
            source = re.sub(r'<a href="#nested-classes">Classes</a>(?: &#124;)?', "", source)
            page.write_text(source, encoding="utf-8")
            if 'href="#nested-classes"' in source:
                raise ValueError(f"Broken Classes link in {page.name}")

    for tree in html.glob("*_8h.js"):
        for page, anchor in re.findall(r'"(\w+\.html)#(\w+)"', tree.read_text(encoding="utf-8")):
            if anchor not in anchors.get(page, set()):
                raise ValueError(f"Broken link in {tree.name}: {page}#{anchor}")


def redirect_old_namespaces(html):
    # Existing bookmarks used V3 for two unrelated extension namespaces.
    redirects = {"namespaceV3.html": "namespaces.html",
                 "namespaceNKikimr_1_1V3.html": "namespaceNKikimr.html"}
    for page in html.glob("*.html"):
        name = page.name
        if name.startswith(("classNDiscoveryMutator_", "classNSolomonStatExtension_")):
            redirects["classV3_" + name.split("_", 1)[1]] = name
        elif "NKikimr_1_1NOperationId" in name:
            redirects[name.replace("NKikimr_", "NKikimr_1_1V3_")] = name

    for old, new in redirects.items():
        (html / old).write_text(
            f'<!doctype html><meta http-equiv="refresh" content="0;url={new}">'
            f'<a href="{new}">Open the API reference</a>\n', encoding="utf-8"
        )


if __name__ == "__main__":
    subprocess.run(["doxygen", "Doxyfile"], check=True)
    output = Path("build-doxygen/html")
    fix_file_links(output)
    fix_and_check_navigation(output)
    redirect_old_namespaces(output)
