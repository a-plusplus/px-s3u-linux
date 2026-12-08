/*
 * as11loader - Firmware loader for PX-S3U (ASICEN ASIE5606B / AS11)
 *
 * Transfers firmware binary to ASICEN USB bridge via usbfs control transfer.
 * No external libraries (libusb) required. Works on any Linux system with C99 and libc.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>

#define TARGET_VID 0x1738
#define TARGET_PID 0x5211
#define WARM_VID   0x0b06
#define WARM_PID   0x0001
#define FW_START_ADDR 0x5399 /* FirmwareStartAddr from loader.ko */

#define FW_SIZE 16384
#define CHUNK_SIZE 512

/* Transfer stages from reverse engineering analysis */
static const struct {
    uint16_t offset;
    uint16_t size;
} stages[4] = {
    { 0x0000, 0x0C00 }, /* Stage 1: 3072 B */
    { 0x2000, 0x0400 }, /* Stage 2: 1024 B */
    { 0x2800, 0x1000 }, /* Stage 3: 4096 B */
    { 0x3800, 0x0800 }, /* Stage 4: 2048 B */
};

/* Check if device with given VID/PID is present in /sys/bus/usb/devices/ */
static int is_device_present(uint16_t target_vid, uint16_t target_pid) {
    const char *sys_dir = "/sys/bus/usb/devices";
    DIR *d = opendir(sys_dir);
    if (!d) return 0;

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;

        char path[512];
        snprintf(path, sizeof(path), "%s/%s/idVendor", sys_dir, entry->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        unsigned int vid = 0;
        if (fscanf(f, "%x", &vid) != 1) { fclose(f); continue; }
        fclose(f);

        snprintf(path, sizeof(path), "%s/%s/idProduct", sys_dir, entry->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        unsigned int pid = 0;
        if (fscanf(f, "%x", &pid) != 1) { fclose(f); continue; }
        fclose(f);

        if (vid == target_vid && pid == target_pid) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

/* Auto-detect device path from /sys/bus/usb/devices/ */
static int find_device_path(char *dev_path, size_t max_len) {
    const char *sys_dir = "/sys/bus/usb/devices";
    DIR *d = opendir(sys_dir);
    if (!d) return -1;

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;

        char path[512];
        snprintf(path, sizeof(path), "%s/%s/idVendor", sys_dir, entry->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        unsigned int vid = 0;
        if (fscanf(f, "%x", &vid) != 1) { fclose(f); continue; }
        fclose(f);

        snprintf(path, sizeof(path), "%s/%s/idProduct", sys_dir, entry->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        unsigned int pid = 0;
        if (fscanf(f, "%x", &pid) != 1) { fclose(f); continue; }
        fclose(f);

        if (vid == TARGET_VID && pid == TARGET_PID) {
            /* Found! Read busnum and devnum */
            unsigned int busnum = 0, devnum = 0;
            snprintf(path, sizeof(path), "%s/%s/busnum", sys_dir, entry->d_name);
            f = fopen(path, "r");
            if (f) {
                if (fscanf(f, "%u", &busnum) != 1) busnum = 0;
                fclose(f);
            }

            snprintf(path, sizeof(path), "%s/%s/devnum", sys_dir, entry->d_name);
            f = fopen(path, "r");
            if (f) {
                if (fscanf(f, "%u", &devnum) != 1) devnum = 0;
                fclose(f);
            }

            if (busnum && devnum) {
                snprintf(dev_path, max_len, "/dev/bus/usb/%03u/%03u", busnum, devnum);
                closedir(d);
                return 0;
            }
        }
    }
    closedir(d);
    return -1;
}

/* Resolve firmware path across standard search locations */
static int find_firmware_file(const char *specified_path, char *resolved_path, size_t max_len) {
    if (specified_path && access(specified_path, R_OK) == 0) {
        strncpy(resolved_path, specified_path, max_len - 1);
        resolved_path[max_len - 1] = '\0';
        return 0;
    }

    /* Standard candidates */
    const char *candidates[8];
    int count = 0;

    candidates[count++] = "as11loader.bin";
    candidates[count++] = "/lib/firmware/as11loader.bin";
    candidates[count++] = "/usr/local/lib/firmware/as11loader.bin";
    candidates[count++] = "/etc/as11loader.bin";

    /* Also try relative to the executable path */
    char exe_path[512];
    char exe_dir_fw[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
        exe_path[len] = '\0';
        char *dir = dirname(exe_path);
        snprintf(exe_dir_fw, sizeof(exe_dir_fw), "%s/as11loader.bin", dir);
        candidates[count++] = exe_dir_fw;
    }

    for (int i = 0; i < count; i++) {
        if (access(candidates[i], R_OK) == 0) {
            strncpy(resolved_path, candidates[i], max_len - 1);
            resolved_path[max_len - 1] = '\0';
            return 0;
        }
    }

    return -1;
}

int main(int argc, char **argv) {
    char dev_path[256] = {0};
    const char *specified_fw = NULL;
    char fw_path[512] = {0};

    if (argc >= 2) {
        /* Check if argv[1] is a firmware path or device path */
        if (strncmp(argv[1], "/dev/bus/usb/", 13) == 0) {
            strncpy(dev_path, argv[1], sizeof(dev_path) - 1);
        } else {
            specified_fw = argv[1];
        }
    }
    if (argc >= 3) {
        specified_fw = argv[2];
    }

    printf("=== PX-S3U Firmware Loader (AS11) ===\n");

    /* 1. Locate device */
    if (dev_path[0] == '\0') {
        printf("[*] Searching for ASICEN AUSBDTV (%04x:%04x)...\n", TARGET_VID, TARGET_PID);
        if (find_device_path(dev_path, sizeof(dev_path)) != 0) {
            if (is_device_present(WARM_VID, WARM_PID)) {
                printf("[+] PX-S3U is already initialized and running in warm state (%04x:%04x).\n",
                       WARM_VID, WARM_PID);
                return 0;
            }
            fprintf(stderr, "[-] Device %04x:%04x not found in /sys/bus/usb/devices/\n", TARGET_VID, TARGET_PID);
            fprintf(stderr, "    Usage: %s [/dev/bus/usb/BBB/DDD] [path/to/as11loader.bin]\n", argv[0]);
            return 1;
        }
    }
    printf("[+] Found cold device at: %s\n", dev_path);

    /* 2. Locate and load firmware binary */
    if (find_firmware_file(specified_fw, fw_path, sizeof(fw_path)) != 0) {
        fprintf(stderr, "[-] Firmware file not found (checked: current dir, /lib/firmware/as11loader.bin, executable dir)\n");
        return 1;
    }
    printf("[*] Reading firmware file: %s\n", fw_path);
    FILE *fw_file = fopen(fw_path, "rb");
    if (!fw_file) {
        perror("[-] Failed to open firmware file");
        return 1;
    }
    uint8_t fw[FW_SIZE];
    size_t nread = fread(fw, 1, FW_SIZE, fw_file);
    fclose(fw_file);

    if (nread != FW_SIZE) {
        fprintf(stderr, "[-] Firmware size mismatch: read %zu bytes (expected %d)\n", nread, FW_SIZE);
        return 1;
    }
    printf("[+] Firmware loaded (%zu bytes)\n", nread);

    /* 3. Open device */
    int fd = open(dev_path, O_RDWR);
    if (fd < 0) {
        perror("[-] Failed to open USB device node (try running with sudo)");
        return 1;
    }

    /* 4. Execute 4 stages of firmware transfer */
    printf("[*] Starting firmware download...\n");

    for (int s = 0; s < 4; s++) {
        uint16_t stage_base = stages[s].offset;
        uint16_t remain = stages[s].size;
        uint16_t addr = stage_base;

        printf("  [Stage %d] Address 0x%04x - 0x%04x (%u bytes)... ",
               s + 1, stage_base, stage_base + remain - 1, remain);
        fflush(stdout);

        while (remain > 0) {
            uint16_t chunk = (remain > CHUNK_SIZE) ? CHUNK_SIZE : remain;
            uint8_t req = 0xAB;

            /* Final chunk of stage 4 uses 0xAC (trigger execution) */
            if (s == 3 && remain == chunk) {
                req = 0xAC;
            }

            struct usbdevfs_ctrltransfer ctrl = {
                .bRequestType = 0x40,           /* Vendor, Device, Host-to-Device */
                .bRequest     = req,
                .wValue       = addr,           /* RAM write address */
                .wIndex       = FW_START_ADDR,  /* FirmwareStartAddr (0x5399) */
                .wLength      = chunk,
                .timeout      = 2000,           /* 2 sec */
                .data         = &fw[addr]
            };

            int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
            if (ret < 0) {
                /* If the last packet triggers a reset/disconnect immediately, ENODEV or ESHUTDOWN is normal */
                if (req == 0xAC && (errno == ENODEV || errno == ESHUTDOWN || errno == EPIPE || errno == EIO)) {
                    printf("reset triggered! ");
                    break;
                }
                printf("\n[-] Failed at addr 0x%04x (req=0x%02x): %s\n", addr, req, strerror(errno));
                close(fd);
                return 1;
            }

            addr += chunk;
            remain -= chunk;
        }
        printf("Success\n");
    }

    /* Trigger USB bus reset if device hasn't automatically disconnected */
    printf("[*] Issuing USB port reset to trigger re-enumeration...\n");
    if (ioctl(fd, USBDEVFS_RESET, 0) < 0) {
        /* If errno is ENODEV, the device already detached, which is completely normal */
        if (errno == ENODEV) {
            printf("[+] Device detached automatically (clean disconnect).\n");
        } else {
            printf("[-] USB reset note: %s (safe to ignore)\n", strerror(errno));
        }
    } else {
        printf("[+] USB port reset successful.\n");
    }

    close(fd);
    printf("[+] Firmware download completed successfully!\n");
    printf("[*] Device should re-enumerate as 0B06:0001 in a few moments.\n");
    return 0;
}
