FROM mcr.microsoft.com/devcontainers/base:ubuntu-24.04

COPY sh-root-bashrc /root/.bashrc
COPY sh-home-profile /home/vscode/.profile
COPY run.sh /opt/run.sh

RUN apt update && \
    # Add the Ettus Research PPA for latest UHD
    apt install -y software-properties-common && \
    add-apt-repository -y ppa:ettusresearch/uhd && \
    # build essential and UHD dependencies
    apt install -y --no-install-recommends \
    build-essential gcc gdb git tree \
    ssh net-tools inetutils-ping libnss-mdns \
    libuhd-dev uhd-host libboost-program-options-dev \
    # dependencies for RadarKit
    libfftw3-dev libnetcdf-dev libssl-dev libarchive-dev && \
    rm -rf /var/lib/apt/lists/* ; \
    # misc setup
    chown -R vscode:vscode /home/vscode && \
    chmod +x /opt/run.sh && \
    mkdir /root/Developer

# UHD 4.9, built from source into /opt/uhd-4.9, alongside the PPA's UHD in /usr.
# The N310 runs UHD 4.9 because the 4.10/4.11 N3xx FPGA image cannot drive front-panel
# GPIO from the radio (missing radio_gpio_src_ddr assignment, fixed upstream in 7ad48bfea
# but not yet released). Host UHD must match the N310's filesystem version.
#   Programs:   make -B UHD_PREFIX=/opt/uhd-4.9
#   UHD tools:  source /opt/uhd-4.9/setup.sh
ARG UHD_ALT_VERSION=4.9.0.0
ARG UHD_ALT_PREFIX=/opt/uhd-4.9
RUN apt update && \
    apt install -y --no-install-recommends \
    cmake ninja-build python3-mako python3-numpy python3-requests python3-ruamel.yaml \
    libboost-chrono-dev libboost-date-time-dev libboost-filesystem-dev \
    libboost-serialization-dev libboost-system-dev libboost-test-dev libboost-thread-dev \
    libusb-1.0-0-dev && \
    rm -rf /var/lib/apt/lists/* && \
    git clone --depth 1 --branch v${UHD_ALT_VERSION} https://github.com/EttusResearch/uhd.git /tmp/uhd && \
    cmake -S /tmp/uhd/host -B /tmp/uhd/host/build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=${UHD_ALT_PREFIX} \
    -DCMAKE_INSTALL_RPATH=${UHD_ALT_PREFIX}/lib \
    -DENABLE_PYTHON_API=OFF -DENABLE_MANUAL=OFF -DENABLE_DOXYGEN=OFF -DENABLE_MAN_PAGES=OFF \
    -DENABLE_TESTS=OFF -DENABLE_DPDK=OFF -DENABLE_SIM=OFF -DENABLE_OCTOCLOCK=OFF \
    -DENABLE_B100=OFF -DENABLE_B200=OFF -DENABLE_USRP1=OFF -DENABLE_USRP2=OFF \
    -DENABLE_X300=OFF -DENABLE_X400=OFF -DENABLE_E300=OFF -DENABLE_E320=OFF \
    -DENABLE_MPMD=ON -DENABLE_N300=ON -DENABLE_EXAMPLES=ON -DENABLE_UTILS=ON && \
    cmake --build /tmp/uhd/host/build && \
    cmake --install /tmp/uhd/host/build && \
    rm -rf /tmp/uhd && \
    # N310 FPGA images for this version, e.g. for uhd_image_loader
    ${UHD_ALT_PREFIX}/bin/uhd_images_downloader -t n3xx_n310_fpga_default -y && \
    printf '%s\n' \
    "# Use UHD ${UHD_ALT_VERSION} in this shell:  source ${UHD_ALT_PREFIX}/setup.sh" \
    "export PATH=${UHD_ALT_PREFIX}/bin:${UHD_ALT_PREFIX}/lib/uhd/examples:${UHD_ALT_PREFIX}/lib/uhd/utils:\$PATH" \
    "export LD_LIBRARY_PATH=${UHD_ALT_PREFIX}/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}" \
    > ${UHD_ALT_PREFIX}/setup.sh

# Python for plot_rx.py: matplotlib from apt, blib-py (the plot theme) from PyPI.
# Its own layer after the UHD build, so changing it does not rebuild UHD.
# Ubuntu 24.04 marks the system Python as externally managed (PEP 668), hence
# --break-system-packages; pip keeps apt's numpy and matplotlib, which already satisfy blib-py.
RUN apt update && \
    apt install -y --no-install-recommends python3-matplotlib python3-pip && \
    rm -rf /var/lib/apt/lists/* && \
    pip3 install --no-cache-dir --break-system-packages blib-py

# clang-format, for the code style in .clang-format (clang-format -i src/*.cpp include/*.hpp).
# Its own layer after the UHD build, so adding it does not rebuild UHD.
RUN apt update && \
    apt install -y --no-install-recommends clang-format && \
    rm -rf /var/lib/apt/lists/*

# RUN echo "net.core.rmem_default=33554432" >> /etc/sysctl.conf && \
#     echo "net.core.rmem_max=33554432" >> /etc/sysctl.conf && \
#     echo "net.core.wmem_default=33554432" >> /etc/sysctl.conf && \
#     echo "net.core.wmem_max=33554432" >> /etc/sysctl.conf

CMD ["/opt/run.sh"]
