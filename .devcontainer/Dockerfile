FROM mcr.microsoft.com/devcontainers/base:ubuntu-24.04

COPY sh-root-bashrc /root/.bashrc
COPY sh-home-profile /home/vscode/.profile
COPY run.sh /opt/run.sh

RUN apt update && \
    # Add the Ettus Research PPA for UHD. It must match the N310's MPM (4.11): check
    # uhd_config_info --version after a rebuild, since the PPA moves to new releases.
    apt install -y software-properties-common && \
    add-apt-repository -y ppa:ettusresearch/uhd && \
    # build essential and UHD dependencies
    apt install -y --no-install-recommends \
    build-essential gcc gdb git tree \
    ssh net-tools inetutils-ping libnss-mdns \
    libuhd-dev uhd-host libboost-program-options-dev \
    # dependencies for RadarKit
    libfftw3-dev libnetcdf-dev libssl-dev libarchive-dev \
    # Python for util/dataview.py
    python3-matplotlib python3-pip \
    # clang-format, for the code style in .clang-format (clang-format -i src/*.cpp include/*.hpp)
    clang-format && \
    rm -rf /var/lib/apt/lists/* ; \
    # misc setup
    chown -R vscode:vscode /home/vscode && \
    chmod +x /opt/run.sh && \
    mkdir /root/Developer

# N310 FPGA images for this UHD, e.g. for uhd_image_loader. The 4.11 release images leave the
# front-panel GPIO tristated when driven from the radio (no trigger): the N310 runs an HG image
# built from UHD master instead, until a release has the fix.
RUN uhd_images_downloader -t n3xx_n310_fpga_default -y

RUN pip3 install --no-cache-dir --break-system-packages blib-py

CMD ["/opt/run.sh"]
