#!/bin/bash

set -e

LOGIN=${SUDO_USER:-$(id -un)}

echo " Load eBPF objects..."

sudo ./load_bpf_setup
sudo chown -R "$LOGIN" /sys/fs/bpf

