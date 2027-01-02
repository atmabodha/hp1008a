/*
 * hp1008_usbd.c - Native macOS IOKit USB bridge daemon & CLI tool
 *                 for HP Laser 1003 / 1006 / 1008 (a/w) SPL3 printers.
 *
 * Why this exists:
 *   1. On SIP-enabled macOS, /usr/libexec/cups/backend is read-only, while
 *      CUPS's built-in "usb" backend fails on this dual-mode printer and
 *      macOS's "ippusbd" flips Interface 0 to Alt 1 (7/1/4 IPP-over-USB).
 *   2. Running as a root LaunchDaemon listening strictly on 127.0.0.1:9108
 *      allows CUPS's built-in "socket://127.0.0.1:9108" backend to deliver
 *      raw SPL3 streams with zero SIP modifications.
 *   3. Before each job, this daemon finds the HP USB printer via IOKit,
 *      seizes the device/interface, switches Interface 0 back to Alt 0
 *      (class 7 / subclass 1 / protocol 2 = classic raw bidirectional),
 *      and streams the SPL3 payload to the Bulk OUT endpoint.
 *   4. The CUPS connection stays open until the USB transfer ends. If it fails,
 *      the queue is paused while the job is still active, so CUPS keeps the job
 *      and prints it again once the queue is resumed.
 *
 * Usage:
 *   hp1008-usbd --probe                Dump connected HP USB printer info
 *   hp1008-usbd --send <file.spl>      Send a raw SPL3 file to USB printer
 *   hp1008-usbd --daemon [--port 9108] [--queue NAME]
 *                                      Run local loopback print bridge daemon
 *
 * Build:
 *   clang -O2 -Wall -Wextra src/hp1008_usbd.c -o build/hp1008-usbd \
 *         -framework IOKit -framework CoreFoundation
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define HP_VENDOR_ID            0x03F0
#define HP_1008A_PRODUCT_ID     0x069E
#define DEFAULT_LISTEN_PORT     9108
#define DEFAULT_QUEUE_NAME      "HP_Laser_1008a"
#define USB_CHUNK_SIZE          16384
#define USB_NO_DATA_TIMEOUT_MS  60000
#define USB_COMP_TIMEOUT_MS     120000

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

typedef struct {
    bool found;
    uint8_t iface_num;
    uint8_t alt_setting;
} ClassicPrinterAlt;

/*
 * Parse the USB Configuration Descriptor to locate a classic printer
 * interface/alternate-setting: bInterfaceClass=7, bInterfaceSubClass=1,
 * bInterfaceProtocol=2 (Bidirectional raw printer, NOT 4 = IPP-over-USB).
 */
static ClassicPrinterAlt find_classic_printer_alt(IOUSBDeviceInterface **dev,
                                                  bool verbose) {
    ClassicPrinterAlt result = { false, 0, 0 };
    IOUSBConfigurationDescriptorPtr cfg = NULL;
    IOReturn kr = (*dev)->GetConfigurationDescriptorPtr(dev, 0, &cfg);
    if (kr != kIOReturnSuccess || !cfg) {
        if (verbose)
            fprintf(stderr, "hp1008-usbd: GetConfigurationDescriptorPtr failed: 0x%08x\n", kr);
        return result;
    }

    uint16_t total_len = USBToHostWord(cfg->wTotalLength);
    const uint8_t *p = (const uint8_t *)cfg;
    const uint8_t *end = p + total_len;

    while (p + 2 <= end) {
        uint8_t desc_len = p[0];
        uint8_t desc_type = p[1];
        if (desc_len < 2 || p + desc_len > end)
            break;

        if (desc_type == kUSBInterfaceDesc && desc_len >= 9) {
            uint8_t if_num   = p[2];
            uint8_t alt_set  = p[3];
            uint8_t num_eps  = p[4];
            uint8_t cls      = p[5];
            uint8_t subcls   = p[6];
            uint8_t proto    = p[7];
            if (verbose) {
                fprintf(stderr,
                        "  Interface %u alt %u: class=0x%02x sub=0x%02x proto=0x%02x eps=%u%s\n",
                        if_num, alt_set, cls, subcls, proto, num_eps,
                        (cls == 7 && subcls == 1 && proto == 2) ? "  <-- CLASSIC RAW" :
                        (cls == 7 && subcls == 1 && proto == 4) ? "  (IPP-over-USB)" : "");
            }
            if (!result.found && cls == 7 && subcls == 1 && proto == 2) {
                result.found = true;
                result.iface_num = if_num;
                result.alt_setting = alt_set;
            }
        }
        p += desc_len;
    }

    return result;
}

static bool get_cf_string_prop(io_service_t svc, CFStringRef key, char *out, size_t out_len) {
    out[0] = '\0';
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!ref)
        return false;
    bool ok = false;
    if (CFGetTypeID(ref) == CFStringGetTypeID()) {
        ok = CFStringGetCString((CFStringRef)ref, out, (CFIndex)out_len, kCFStringEncodingUTF8);
    }
    CFRelease(ref);
    return ok;
}

static bool get_cf_int_prop(io_service_t svc, CFStringRef key, int *out) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!ref)
        return false;
    bool ok = false;
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
        ok = CFNumberGetValue((CFNumberRef)ref, kCFNumberIntType, out);
    }
    CFRelease(ref);
    return ok;
}

static IOUSBDeviceInterface **open_device_interface(io_service_t usb_dev) {
    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    IOReturn kr = IOCreatePlugInInterfaceForService(
        usb_dev, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    if (kr != kIOReturnSuccess || !plug) {
        fprintf(stderr, "hp1008-usbd: IOCreatePlugInInterfaceForService(dev) failed: 0x%08x\n", kr);
        return NULL;
    }

    IOUSBDeviceInterface **dev = NULL;
    HRESULT hr = (*plug)->QueryInterface(
        plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID), (LPVOID *)&dev);
    (*plug)->Release(plug);
    if (hr != 0 || !dev) {
        fprintf(stderr, "hp1008-usbd: QueryInterface(IOUSBDeviceInterface) failed: 0x%08x\n", (unsigned)hr);
        return NULL;
    }
    return dev;
}

/* Find the matching HP Laser 1003-1008 USB device service. */
static io_service_t find_hp_printer_service(uint16_t target_pid, bool probe_all) {
    const char *classes[] = { "IOUSBHostDevice", kIOUSBDeviceClassName };
    io_service_t chosen = IO_OBJECT_NULL;
    bool found_any = false;

    for (size_t c = 0; c < 2 && chosen == IO_OBJECT_NULL && !found_any; c++) {
        CFMutableDictionaryRef match = IOServiceMatching(classes[c]);
        if (!match)
            continue;

        io_iterator_t iter = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
        if (kr != KERN_SUCCESS)
            continue;

        io_service_t svc;
        while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
            int vid = 0;
            if (!get_cf_int_prop(svc, CFSTR("idVendor"), &vid) || vid != HP_VENDOR_ID) {
                IOObjectRelease(svc);
                continue;
            }
            found_any = true;
            int pid = 0;
            char prod[128], serial[128], owner[128];
            get_cf_int_prop(svc, CFSTR("idProduct"), &pid);
            if (!get_cf_string_prop(svc, CFSTR("USB Product Name"), prod, sizeof(prod)))
                get_cf_string_prop(svc, CFSTR("kUSBProductString"), prod, sizeof(prod));
            if (!get_cf_string_prop(svc, CFSTR("USB Serial Number"), serial, sizeof(serial)))
                get_cf_string_prop(svc, CFSTR("kUSBSerialNumberString"), serial, sizeof(serial));
            get_cf_string_prop(svc, CFSTR("UsbExclusiveOwner"), owner, sizeof(owner));

            if (probe_all) {
                fprintf(stderr, "Found HP USB device (%s): VID=0x%04x PID=0x%04x product=\"%s\" serial=\"%s\" owner=\"%s\"\n",
                        classes[c], HP_VENDOR_ID, pid, prod, serial, owner[0] ? owner : "(none)");
                IOUSBDeviceInterface **dev = open_device_interface(svc);
                if (dev) {
                    find_classic_printer_alt(dev, true);
                    (*dev)->Release(dev);
                }
                IOObjectRelease(svc);
                continue;
            }

            if (target_pid != 0 && pid == target_pid) {
                chosen = svc;
                break;
            }
            /* Match 1008a PID or any HP device whose product name mentions Laser 100x */
            if (pid == HP_1008A_PRODUCT_ID ||
                strstr(prod, "1008") != NULL ||
                strstr(prod, "1003") != NULL ||
                strstr(prod, "1006") != NULL) {
                chosen = svc;
                break;
            }
            if (chosen == IO_OBJECT_NULL) {
                /* Keep first HP printer-class device as fallback */
                IOUSBDeviceInterface **dev = open_device_interface(svc);
                if (dev) {
                    ClassicPrinterAlt alt = find_classic_printer_alt(dev, false);
                    (*dev)->Release(dev);
                    if (alt.found) {
                        chosen = svc;
                        continue;
                    }
                }
            }
            IOObjectRelease(svc);
        }

        IOObjectRelease(iter);
    }

    return chosen;
}

/* Open the printer, switch to Alt 0 (7/1/2), and stream [data, len] to Bulk OUT. */
static bool send_buffer_to_usb(const uint8_t *data, size_t len, uint16_t target_pid) {
    if (len == 0)
        return true;

    io_service_t usb_dev = find_hp_printer_service(target_pid, false);
    if (usb_dev == IO_OBJECT_NULL) {
        fprintf(stderr, "ERROR: hp1008-usbd: HP Laser 1008a USB device not found\n");
        return false;
    }

    IOUSBDeviceInterface **dev = open_device_interface(usb_dev);
    IOObjectRelease(usb_dev);
    if (!dev)
        return false;

    /* Find classic 7/1/2 interface/alt from config descriptor */
    ClassicPrinterAlt alt = find_classic_printer_alt(dev, false);
    if (!alt.found) {
        fprintf(stderr, "ERROR: hp1008-usbd: no classic 7/1/2 printer interface found\n");
        (*dev)->Release(dev);
        return false;
    }

    /* Seize device (retry up to 5 times if briefly busy) */
    IOReturn kr = kIOReturnError;
    for (int attempt = 0; attempt < 5; attempt++) {
        kr = (*dev)->USBDeviceOpenSeize(dev);
        if (kr == kIOReturnSuccess)
            break;
        fprintf(stderr, "WARN: hp1008-usbd: USBDeviceOpenSeize attempt %d failed: 0x%08x\n",
                attempt + 1, kr);
        if (kr == kIOReturnExclusiveAccess) {
            fprintf(stderr, "ERROR: hp1008-usbd: device held exclusively (check if ippusbd is running)\n");
        }
        usleep(500000);
    }
    if (kr != kIOReturnSuccess) {
        (*dev)->Release(dev);
        return false;
    }

    /* Ensure configuration 1 is active */
    UInt8 cur_cfg = 0;
    if ((*dev)->GetConfiguration(dev, &cur_cfg) != kIOReturnSuccess || cur_cfg == 0) {
        IOUSBConfigurationDescriptorPtr cfg_desc = NULL;
        if ((*dev)->GetConfigurationDescriptorPtr(dev, 0, &cfg_desc) == kIOReturnSuccess && cfg_desc) {
            (*dev)->SetConfiguration(dev, cfg_desc->bConfigurationValue);
        }
    }

    /* Iterate interfaces to locate alt.iface_num */
    IOUSBFindInterfaceRequest req;
    req.bInterfaceClass    = kIOUSBFindInterfaceDontCare;
    req.bInterfaceSubClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceProtocol = kIOUSBFindInterfaceDontCare;
    req.bAlternateSetting  = kIOUSBFindInterfaceDontCare;

    io_iterator_t if_iter = IO_OBJECT_NULL;
    kr = (*dev)->CreateInterfaceIterator(dev, &req, &if_iter);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "ERROR: hp1008-usbd: CreateInterfaceIterator failed: 0x%08x\n", kr);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return false;
    }

    IOUSBInterfaceInterface300 **intf = NULL;
    io_service_t if_svc;
    while ((if_svc = IOIteratorNext(if_iter)) != IO_OBJECT_NULL) {
        IOCFPlugInInterface **plug = NULL;
        SInt32 score = 0;
        kr = IOCreatePlugInInterfaceForService(
            if_svc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
        IOObjectRelease(if_svc);
        if (kr != kIOReturnSuccess || !plug)
            continue;

        IOUSBInterfaceInterface300 **cand = NULL;
        HRESULT hr = (*plug)->QueryInterface(
            plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&cand);
        (*plug)->Release(plug);
        if (hr != 0 || !cand)
            continue;

        UInt8 if_num = 0;
        (*cand)->GetInterfaceNumber(cand, &if_num);
        if (if_num == alt.iface_num) {
            intf = cand;
            break;
        }
        (*cand)->Release(cand);
    }
    IOObjectRelease(if_iter);

    if (!intf) {
        fprintf(stderr, "ERROR: hp1008-usbd: USB interface %u not found\n", alt.iface_num);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return false;
    }

    kr = (*intf)->USBInterfaceOpenSeize(intf);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "ERROR: hp1008-usbd: USBInterfaceOpenSeize failed: 0x%08x\n", kr);
        (*intf)->Release(intf);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return false;
    }

    /* Explicitly switch to classic raw printing alternate setting (Alt 0 = 7/1/2) */
    kr = (*intf)->SetAlternateInterface(intf, alt.alt_setting);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "WARN: hp1008-usbd: SetAlternateInterface(%u) returned 0x%08x\n",
                alt.alt_setting, kr);
    }

    /* Locate Bulk OUT pipe */
    UInt8 num_endpoints = 0;
    (*intf)->GetNumEndpoints(intf, &num_endpoints);
    UInt8 bulk_out_pipe = 0;
    for (UInt8 pipe = 1; pipe <= num_endpoints; pipe++) {
        UInt8 dir = 0, num = 0, xfer = 0, interval = 0;
        UInt16 max_pkt = 0;
        if ((*intf)->GetPipeProperties(intf, pipe, &dir, &num, &xfer, &max_pkt, &interval) == kIOReturnSuccess) {
            if (dir == kUSBOut && xfer == kUSBBulk) {
                bulk_out_pipe = pipe;
                break;
            }
        }
    }

    if (bulk_out_pipe == 0) {
        fprintf(stderr, "ERROR: hp1008-usbd: no Bulk OUT pipe on interface %u alt %u\n",
                alt.iface_num, alt.alt_setting);
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return false;
    }

    fprintf(stderr, "INFO: hp1008-usbd: sending %zu bytes to iface %u alt %u pipe %u...\n",
            len, alt.iface_num, alt.alt_setting, bulk_out_pipe);

    size_t sent = 0;
    bool ok = true;
    while (sent < len) {
        UInt32 chunk = (UInt32)((len - sent) > USB_CHUNK_SIZE ? USB_CHUNK_SIZE : (len - sent));
        kr = (*intf)->WritePipeTO(
            intf, bulk_out_pipe, (void *)(data + sent), chunk,
            USB_NO_DATA_TIMEOUT_MS, USB_COMP_TIMEOUT_MS);
        if (kr == kIOUSBPipeStalled) {
            fprintf(stderr, "WARN: hp1008-usbd: pipe stalled at offset %zu, clearing stall and retrying...\n", sent);
            (*intf)->ClearPipeStallBothEnds(intf, bulk_out_pipe);
            kr = (*intf)->WritePipeTO(
                intf, bulk_out_pipe, (void *)(data + sent), chunk,
                USB_NO_DATA_TIMEOUT_MS, USB_COMP_TIMEOUT_MS);
        }
        if (kr != kIOReturnSuccess) {
            fprintf(stderr, "ERROR: hp1008-usbd: WritePipeTO failed at offset %zu/%zu: 0x%08x\n",
                    sent, len, kr);
            ok = false;
            break;
        }
        sent += chunk;
    }

    if (ok) {
        fprintf(stderr, "INFO: hp1008-usbd: sent %zu bytes successfully\n", sent);
    }

    (*intf)->USBInterfaceClose(intf);
    (*intf)->Release(intf);
    (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return ok;
}

static uint8_t *read_fd_all(int fd, size_t *out_len) {
    size_t cap = 65536;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf)
        return NULL;

    while (true) {
        if (len + 16384 > cap) {
            cap *= 2;
            uint8_t *nbuf = (uint8_t *)realloc(buf, cap);
            if (!nbuf) {
                free(buf);
                return NULL;
            }
            buf = nbuf;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            return NULL;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    *out_len = len;
    return buf;
}

/* Pause the CUPS queue. The active job goes back to pending, not completed. */
static void pause_queue(const char *queue) {
    char *const args[] = {
        "cupsdisable", "-r",
        "USB send failed. Check that the printer is connected and on, then resume.",
        (char *)queue, NULL
    };
    pid_t child = 0;
    int status = 0;
    int err = posix_spawn(&child, "/usr/sbin/cupsdisable", NULL, NULL, args, environ);
    if (err != 0) {
        fprintf(stderr, "ERROR: hp1008-usbd: cannot run cupsdisable: %s\n", strerror(err));
        return;
    }
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        fprintf(stderr, "INFO: hp1008-usbd: queue %s is paused\n", queue);
    else
        fprintf(stderr, "ERROR: hp1008-usbd: cupsdisable %s failed\n", queue);
}

static int run_daemon(uint16_t port, uint16_t target_pid, const char *queue) {
    /* No SA_RESTART (signal() would set it), so a stop request interrupts accept(). */
    struct sigaction stop_action;
    memset(&stop_action, 0, sizeof(stop_action));
    stop_action.sa_handler = handle_signal;
    sigaction(SIGINT, &stop_action, NULL);
    sigaction(SIGTERM, &stop_action, NULL);
    signal(SIGPIPE, SIG_IGN);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        fprintf(stderr, "ERROR: hp1008-usbd: socket() failed: %s\n", strerror(errno));
        return 1;
    }

    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* 127.0.0.1 ONLY */

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "ERROR: hp1008-usbd: bind(127.0.0.1:%u) failed: %s\n",
                port, strerror(errno));
        close(srv);
        return 1;
    }

    if (listen(srv, 4) < 0) {
        fprintf(stderr, "ERROR: hp1008-usbd: listen() failed: %s\n", strerror(errno));
        close(srv);
        return 1;
    }

    fprintf(stderr, "INFO: hp1008-usbd: listening on 127.0.0.1:%u\n", port);

    while (g_running) {
        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cli = accept(srv, (struct sockaddr *)&cli_addr, &cli_len);
        if (cli < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "ERROR: hp1008-usbd: accept() failed: %s\n", strerror(errno));
            break;
        }

        size_t job_len = 0;
        uint8_t *job_data = read_fd_all(cli, &job_len);

        if (!job_data) {
            fprintf(stderr, "ERROR: hp1008-usbd: failed reading job from socket\n");
            close(cli);
            continue;
        }

        bool failed = false;
        if (job_len > 0) {
            fprintf(stderr, "INFO: hp1008-usbd: received %zu-byte job from CUPS\n", job_len);
            if (!send_buffer_to_usb(job_data, job_len, target_pid)) {
                fprintf(stderr, "ERROR: hp1008-usbd: failed delivering job to USB printer\n");
                failed = true;
                /* Must happen before close(): closing completes the job. */
                pause_queue(queue);
            }
        }
        close(cli);
        free(job_data);
        if (failed) {
            /* CUPS clears the reason while ending the job, so set it again. */
            sleep(2);
            pause_queue(queue);
        }
    }

    close(srv);
    fprintf(stderr, "INFO: hp1008-usbd: shutting down\n");
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --probe                     Inspect connected HP USB printer\n"
            "  %s --send <file.spl>           Send raw SPL3 file directly via USB\n"
            "  %s --daemon [--port 9108] [--queue NAME]\n"
            "                                 Run loopback socket-to-USB daemon\n",
            prog, prog, prog);
}

int main(int argc, char *argv[]) {
    bool mode_probe = false;
    bool mode_daemon = false;
    const char *send_path = NULL;
    uint16_t port = DEFAULT_LISTEN_PORT;
    uint16_t target_pid = 0;
    const char *queue = DEFAULT_QUEUE_NAME;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--probe") == 0) {
            mode_probe = true;
        } else if (strcmp(argv[i], "--daemon") == 0) {
            mode_daemon = true;
        } else if (strcmp(argv[i], "--send") == 0 && i + 1 < argc) {
            send_path = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--queue") == 0 && i + 1 < argc) {
            queue = argv[++i];
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            target_pid = (uint16_t)strtoul(argv[++i], NULL, 0);
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (mode_probe) {
        find_hp_printer_service(target_pid, true);
        return 0;
    }

    if (send_path) {
        int fd = open(send_path, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "ERROR: hp1008-usbd: cannot open %s: %s\n",
                    send_path, strerror(errno));
            return 1;
        }
        size_t len = 0;
        uint8_t *buf = read_fd_all(fd, &len);
        close(fd);
        if (!buf) {
            fprintf(stderr, "ERROR: hp1008-usbd: failed reading %s\n", send_path);
            return 1;
        }
        bool ok = send_buffer_to_usb(buf, len, target_pid);
        free(buf);
        return ok ? 0 : 1;
    }

    if (mode_daemon) {
        return run_daemon(port, target_pid, queue);
    }

    print_usage(argv[0]);
    return 1;
}
