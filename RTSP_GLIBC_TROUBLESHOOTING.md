# RTSP / GLIBC Troubleshooting

## 1. Board runtime error: `GLIBC_2.38 not found`

### Symptom

Board starts binary and fails immediately with errors like:

```text
./rk3588_camera_zero_1.0: /lib/libc.so.6: version `GLIBC_2.38' not found
```

This can also appear for:

- `libmk_api.so`
- `libZLToolKit.so`

### Root cause

Cross-built artifacts accidentally pulled in glibc 2.38 C23 symbols:

- `__isoc23_strtol`
- `__isoc23_strtoll`
- `__isoc23_sscanf`

The RK3588 board rootfs is older and does not provide those symbols.

### Correct way to diagnose

Do not rely on `strings ... | grep GLIBC_` alone. It is only a rough check.

Use:

```bash
readelf -V <file> | tail -n 80
objdump -T <file> | grep GLIBC_2.38
```

If `objdump` shows `__isoc23_*`, the binary is still not board-compatible.

### Fixes that worked

#### Main project

File:

- `rk3588_camera_zero_1.0/CMakeLists.txt`

Add:

```cmake
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_options(
    -D__GLIBC_USE_C2X_STRTOL=0
    -D__GLIBC_USE_ISOC2X=0
)
```

File:

- `rk3588_camera_zero_1.0/src/rtsp_preview_runner.cpp`

Replace integer parsing based on `std::strtol` with `std::stringstream`.

#### ZLMediaKit

File:

- `third_party/ZLMediaKit-src/CMakeLists.txt`

Add:

```cmake
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_options(
  -D__GLIBC_USE_C2X_STRTOL=0
  -D__GLIBC_USE_ISOC2X=0
)
```

Do **not** add this global macro:

```cmake
-Dsscanf=__isoc99_sscanf
```

It breaks C++ standard headers such as `<cstdio>` and causes compile errors like:

```text
'sscanf' has not been declared in '::'
```

#### Compatibility shims

Added these files:

- `third_party/ZLMediaKit-src/3rdpart/ZLToolKit/src/Util/glibc_compat.c`
- `third_party/ZLMediaKit-src/api/source/glibc_compat.c`

They provide:

- `__isoc23_sscanf`
- `__isoc23_strtol`
- `__isoc23_strtoll`

and forward internally to old libc-compatible functions.

### Success criterion before deploying to board

All of these must produce no output:

```bash
objdump -T rk3588_camera_zero_1.0 | grep GLIBC_2.38
objdump -T libmk_api.so | grep GLIBC_2.38
objdump -T libZLToolKit.so | grep GLIBC_2.38
```

If any line still appears, do not test on board yet.

## 2. RTSP runtime failure: `address already in use`

### Symptom

Board log shows:

```text
Bind socket failed: address already in use
mk_http_server_start | Listen on :: 80 failed: address already in use
[rtsp] ZlmPublisher Init failed
```

### Root cause

The RTSP preview runner defaults to:

- `rtsp_port = 554`
- `http_port = 80`
- `rtc_port = 8000`

Port `80` is already occupied by another service on the board, so publisher initialization fails.

### Fix

Run RTSP preview with non-conflicting ports, for example:

```bash
./rk3588_camera_zero_1.0 \
  --rtsp-preview \
  --rtsp-device /dev/video22 \
  --rtsp-width 1280 \
  --rtsp-height 720 \
  --rtsp-fps 25 \
  --rtsp-port 8554 \
  --rtsp-http-port 8080 \
  --rtsp-rtc-port 10000
```

### Optional check

To see what is already occupying port 80 on the board:

```bash
ss -lntp | grep ':80 '
```

## 3. RTSP starts, then crashes in MPP encoder thread

### Symptom

Board log shows RTSP server startup succeeded:

```text
TCP server listening on [::]: 8080
TCP server listening on [::]: 8554
[rtsp] preview started
```

Then the process crashes with:

```text
Segmentation fault
```

Under `gdb`, the key stop looks like:

```text
Thread 2 "mpp_h264e_xxx" received signal SIGSEGV
... in mpp_data_preset_v2() from /lib/librockchip_mpp.so.1
```

### Meaning

This is not an RTSP server issue.

It means:

- camera capture is already running
- RTSP server is already running
- crash happens when the first raw frame is fed into Rockchip MPP encoder

The failure scope is:

```text
camera dmabuf -> MPP encoder input
```

### What to inspect first

The highest-risk metadata passed to MPP are:

- `IO_FD_t.size`
- `IO_FD_t.hor_stride`
- `IO_FD_t.ver_stride`
- `IO_FD_t.format`

### Safer first adjustment

Avoid passing page-aligned camera allocation length directly as MPP input size.

Prefer:

- `size = sizeimage` or exact NV12 frame size
- `hor_stride = align16(bytesperline)`
- `ver_stride = align16(height)`

and avoid depending on `base` unless CPU-side access is truly needed.

### Useful gdb commands

After the crash stops inside `gdb`:

```gdb
bt
thread apply all bt
```

Meaning:

- `bt`: print current crashing thread stack
- `thread apply all bt`: print all thread stacks
