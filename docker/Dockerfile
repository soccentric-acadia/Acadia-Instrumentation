# Build container: the exact package set CI installs (tools/ci/deps-ubuntu.sh)
# so `make build` on a stock host needs only make + Docker, no sudo.
FROM ubuntu:24.04
COPY tools/ci/deps-ubuntu.sh /tmp/deps-ubuntu.sh
RUN sh /tmp/deps-ubuntu.sh && rm -rf /var/lib/apt/lists/* /tmp/deps-ubuntu.sh
