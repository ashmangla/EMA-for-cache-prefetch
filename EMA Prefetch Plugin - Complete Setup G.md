# EMA Prefetch Plugin - Complete Setup Guide

## Prerequisites

- Apache Traffic Server 9.2.3 installed
- Apache web server running (or Python simple HTTP server)
- Root/sudo access
- g++ compiler

## Step 1: Create Working Directory

```bash
# Create project structure
mkdir -p ~/ats-ml-prefetch/{plugins,traffic,logs}
cd ~/ats-ml-prefetch
```

## Step 2: Save the EMA Plugin Code

```bash
cd ~/ats-ml-prefetch/plugins

# Create the plugin file
nano ema_prefetch.cc
```

**Paste the redesigned EMA plugin code from the artifact, then save (Ctrl+X, Y, Enter)**

## Step 3: Compile the Plugin

```bash
# Compile with ATS headers
g++ -std=c++11 -shared -fPIC -o ema_prefetch.so ema_prefetch.cc \
    -I/usr/include/trafficserver \
    -L/usr/lib64 \
    -ltsutil

# Check compilation result
echo $?
# Expected output: 0 (success)

# If error, check:
ls -l /usr/include/trafficserver/ts.h
# Should exist. If not, install: sudo apt-get install trafficserver-dev
```

**Common Compilation Issues:**
```bash
# If "ts.h not found":
find /usr -name "ts.h" 2>/dev/null
# Use the path found in -I flag

# If "libtsutil.so not found":
find /usr -name "libtsutil.so" 2>/dev/null
# Use the directory in -L flag
```

## Step 4: Install the Plugin