// l8probe: dump the Zoom L-8 USB descriptors and interface ownership without
// opening (and therefore without disturbing) the device.
//
// Build: make probe   Run: build/l8probe [--try-open]
//   --try-open  additionally attempts a non-seizing open of each interface and
//               reports whether another client holds it exclusively.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdio.h>
#include <string.h>

#define L8_VID 0x1686
#define L8_PID 0x0525

static const char *ep_type(uint8_t attr) {
	static const char *t[] = {"control", "isoch", "bulk", "interrupt"};
	return t[attr & 3];
}

static void dump_config(const uint8_t *p, size_t len) {
	size_t off = 0;
	while (off + 2 <= len) {
		uint8_t bl = p[off], ty = p[off + 1];
		if (bl < 2 || off + bl > len)
			break;
		const uint8_t *d = p + off;
		switch (ty) {
		case 2:
			printf("config: wTotalLength=%u bNumInterfaces=%u bConfigurationValue=%u bmAttributes=0x%02x MaxPower=%umA\n",
			       d[2] | d[3] << 8, d[4], d[5], d[7], d[8] * 2);
			break;
		case 4:
			printf("  interface %u alt %u: class=%u subclass=%u protocol=%u endpoints=%u\n", d[2], d[3], d[5], d[6], d[7],
			       d[4]);
			break;
		case 5:
			printf("    endpoint 0x%02x %s %s wMaxPacketSize=%u bInterval=%u\n", d[2], (d[2] & 0x80) ? "IN " : "OUT",
			       ep_type(d[3]), (d[4] | d[5] << 8) & 0x7ff, d[6]);
			break;
		case 11:
			printf("  IAD: first=%u count=%u class=%u subclass=%u protocol=%u\n", d[2], d[3], d[4], d[5], d[6]);
			break;
		default:
			printf("    descriptor type 0x%02x len %u:", ty, bl);
			for (int i = 2; i < bl; i++)
				printf(" %02x", d[i]);
			printf("\n");
		}
		off += bl;
	}
}

static void list_user_clients(io_service_t svc, const char *indent) {
	io_iterator_t it;
	if (IORegistryEntryGetChildIterator(svc, kIOServicePlane, &it) != KERN_SUCCESS)
		return;
	io_object_t child;
	while ((child = IOIteratorNext(it))) {
		io_name_t cls, name;
		IOObjectGetClass(child, cls);
		IORegistryEntryGetName(child, name);
		if (strstr(cls, "UserClient") || !strstr(cls, "IOUSBHostInterface"))
			printf("%s- %s (%s)\n", indent, name, cls);
		IOObjectRelease(child);
	}
	IOObjectRelease(it);
}

int main(int argc, char **argv) {
	int try_open = argc > 1 && !strcmp(argv[1], "--try-open");
	CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
	int vid = L8_VID, pid = L8_PID;
	CFDictionarySetValue(match, CFSTR("idVendor"), CFNumberCreate(NULL, kCFNumberIntType, &vid));
	CFDictionarySetValue(match, CFSTR("idProduct"), CFNumberCreate(NULL, kCFNumberIntType, &pid));
	io_service_t dev = IOServiceGetMatchingService(kIOMainPortDefault, match);
	if (!dev) {
		fprintf(stderr, "L-8 (%04x:%04x) not found\n", L8_VID, L8_PID);
		return 1;
	}
	uint64_t regid = 0;
	IORegistryEntryGetRegistryEntryID(dev, &regid);
	printf("device: %04x:%04x registry-id=0x%llx\n", L8_VID, L8_PID, regid);
	printf("device children (drivers / user clients):\n");
	list_user_clients(dev, "  ");

	IOCFPlugInInterface **plug = NULL;
	SInt32 score;
	kern_return_t kr = IOCreatePlugInInterfaceForService(dev, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
	if (kr || !plug) {
		fprintf(stderr, "IOCreatePlugInInterfaceForService(device): 0x%x\n", kr);
		return 1;
	}
	IOUSBDeviceInterface650 **di = NULL;
	(*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&di);
	IODestroyPlugInInterface(plug);
	UInt8 ncfg = 0;
	(*di)->GetNumberOfConfigurations(di, &ncfg);
	for (UInt8 c = 0; c < ncfg; c++) {
		IOUSBConfigurationDescriptorPtr cd = NULL;
		if ((*di)->GetConfigurationDescriptorPtr(di, c, &cd) == kIOReturnSuccess)
			dump_config((const uint8_t *)cd, cd->wTotalLength);
	}

	io_iterator_t it;
	IOUSBFindInterfaceRequest req = {kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
	                                 kIOUSBFindInterfaceDontCare};
	if ((*di)->CreateInterfaceIterator(di, &req, &it) == kIOReturnSuccess) {
		io_service_t intf;
		while ((intf = IOIteratorNext(it))) {
			CFNumberRef n = IORegistryEntryCreateCFProperty(intf, CFSTR("bInterfaceNumber"), NULL, 0);
			int num = -1;
			if (n) {
				CFNumberGetValue(n, kCFNumberIntType, &num);
				CFRelease(n);
			}
			printf("interface %d clients:\n", num);
			list_user_clients(intf, "  ");
			if (try_open) {
				IOCFPlugInInterface **ip = NULL;
				if (IOCreatePlugInInterfaceForService(intf, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ip, &score) ==
				        KERN_SUCCESS &&
				    ip) {
					IOUSBInterfaceInterface650 **ii = NULL;
					(*ip)->QueryInterface(ip, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID650), (LPVOID *)&ii);
					IODestroyPlugInInterface(ip);
					IOReturn r = (*ii)->USBInterfaceOpen(ii);
					printf("  non-seizing open: 0x%08x%s\n", r,
					       r == kIOReturnExclusiveAccess ? " (held exclusively by another client)" : r == 0 ? " (free)" : "");
					if (r == kIOReturnSuccess)
						(*ii)->USBInterfaceClose(ii);
					(*ii)->Release(ii);
				}
			}
			IOObjectRelease(intf);
		}
		IOObjectRelease(it);
	}
	(*di)->Release(di);
	IOObjectRelease(dev);
	return 0;
}
