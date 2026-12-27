# SPDX-License-Identifier: GPL-2.0-only
"""Small, in-memory guest ports. No package code is run on the host."""

# Neofetch 7 predates Usherb. Retain the upstream script, license, argument
# parser, formatting and custom config support. Use the plain text backend and
# the probes that are available on a serial console without /sys or a desktop.
PROFILE = b"""
stdout=on
no_config=on
get_packages() {
    local manager name version
    packages=0
    while read -r manager name version; do
        ((++packages))
    done < /etc/usherb.packages
}
print_info() {
    info title
    info underline
    info "OS" distro
    info "Kernel" kernel
    info "Packages" packages
    info "Shell" shell
    info "Terminal" term
}
"""


def neofetch(data):
    """Adapt the stock 7.x script only after verifying the package archive."""
    intro = b"read -rd '' config <<'EOF'\n"
    if intro not in data or b"get_os() {" not in data:
        return data
    head, _, rest = data.partition(intro)
    config, sep, body = rest.partition(b"\nEOF\n")
    detect = b"case $kernel_name in\n"
    distro = b"Linux|BSD|MINIX)"
    if not sep or detect not in body or distro not in body:
        raise ValueError("Unsupported Neofetch layout")
    body = body.replace(detect, detect + b"        Usherb) os=Usherb ;;\n", 1)
    body = body.replace(distro, b'Usherb) distro="$kernel_name" ;;\n        ' + distro, 1)
    # A large here-document would need a temporary file larger than an
    # Usherb ext2 block. A literal assignment preserves the quoted text.
    literal = (config + PROFILE).replace(b"'", b"'\\''")
    return head + b"config='" + literal + b"'\n" + body
