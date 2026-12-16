#!/usr/bin/env bash
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive

# 1. Add PGDG repo for PostgreSQL 18
apt-get update && apt-get install -y gnupg curl ca-certificates lsb-release
echo "deb http://apt.postgresql.org/pub/repos/apt $(lsb_release -cs)-pgdg main" \
  > /etc/apt/sources.list.d/pgdg.list
curl -fsSL https://www.postgresql.org/media/keys/ACCC4CF8.asc | \
  gpg --dearmor -o /etc/apt/trusted.gpg.d/pgdg.gpg

# 2. Add Apache Arrow repo
curl -fsSL "https://apache.jfrog.io/artifactory/arrow/$(lsb_release --id --short | tr 'A-Z' 'a-z')/apache-arrow-apt-source-latest-$(lsb_release --codename --short).deb" \
  -o /tmp/arrow-apt.deb
apt-get install -y /tmp/arrow-apt.deb && rm /tmp/arrow-apt.deb

# 3. Install packages
apt-get update && apt-get install -y \
  zip libthrift-dev \
  postgresql-18 postgresql-server-dev-18 \
  libarrow-dev libarrow-acero-dev libparquet-dev \
  cmake g++ make python3 python-is-python3 sudo \
  && rm -rf /var/lib/apt/lists/*

locale-gen en_US.UTF-8 
update-locale LANG=en_US.UTF-8

