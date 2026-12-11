# Comms' layer on the labs' container (pp-cpp-amp's pp-lab, built first by run.sh): the shared libraries the node links
# that the base image lacks (the media stack's video acceleration loader). No compiler: the node is built on the host.
FROM pp-lab
RUN apt-get update \
 && apt-get install -y --no-install-recommends libva2 libva-drm2 libdrm2 \
 && rm -rf /var/lib/apt/lists/*
