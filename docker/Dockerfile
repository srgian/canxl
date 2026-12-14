# Host-side tooling for the QNX CAN XL stack, in one image:
#   - Python TUI (textual) and the stdlib host tools
#   - tshark / termshark with the canxl Wireshark dissector
#   - dlt-viewer (GUI via WSLg / X11) and dlt-tools (dlt-receive, dlt-convert)
#
#   - QEMU: "lab" mode boots the QNX image inside the container on a private bridge, so the
#     tools and the target share one network (needed with Docker Desktop, where --network host
#     is Docker's VM and not the host; see docker/lab.sh)
#
# The QNX image itself is built with the QNX SDP on the host (licensed, not redistributable).
#
#   docker/build.sh            (or: make docker)
#   host/canxl-tools tui       runs in this image automatically when tools are missing natively

ARG UBUNTU=ubuntu:26.04

# ---------------------------------------------------------------- runtime ---
FROM ${UBUNTU}
ENV DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 LC_ALL=C.UTF-8 TERM=xterm-256color COLORTERM=truecolor
RUN apt-get update && apt-get install -y --no-install-recommends \
        python3 python3-textual python3-rich \
        tshark termshark \
        dlt-viewer dlt-tools \
        openssh-client iproute2 iputils-ping procps less ca-certificates util-linux \
        qemu-system-x86 qemu-utils \
        libxcb-cursor0 libgl1 libegl1 fonts-dejavu-core \
    && rm -rf /var/lib/apt/lists/*
COPY tools/wireshark/canxl.lua /usr/local/share/canxl/canxl.lua
COPY docker/entrypoint.sh /usr/local/bin/canxl-entrypoint
COPY docker/lab.sh /usr/local/bin/canxl-lab
RUN chmod 0755 /usr/local/bin/canxl-entrypoint /usr/local/bin/canxl-lab && echo 1 > /etc/canxl-container
ENTRYPOINT ["/usr/local/bin/canxl-entrypoint"]
CMD ["bash"]
