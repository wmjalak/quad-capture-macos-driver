// Dump full USB configuration descriptor of Roland QUAD-CAPTURE
#include <stdio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/IOCFPlugIn.h>

int main(void) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    int vid = 0x0582, pid = 0x012f;
    CFDictionarySetValue(m, CFSTR("idVendor"), CFNumberCreate(NULL, kCFNumberIntType, &vid));
    CFDictionarySetValue(m, CFSTR("idProduct"), CFNumberCreate(NULL, kCFNumberIntType, &pid));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, m);
    if (!svc) { fprintf(stderr, "device not found\n"); return 1; }
    IOCFPlugInInterface **plug; SInt32 score;
    if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score)) { fprintf(stderr, "plugin fail\n"); return 1; }
    IOUSBDeviceInterface650 **dev;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID*)&dev);
    IOUSBConfigurationDescriptorPtr cd;
    if ((*dev)->GetConfigurationDescriptorPtr(dev, 0, &cd)) { fprintf(stderr, "no config desc\n"); return 1; }
    UInt8 *p = (UInt8*)cd; int len = USBToHostWord(cd->wTotalLength);
    printf("config total length %d\n", len);
    for (int i = 0; i < len; ) {
        int l = p[i], t = p[i+1];
        if (l == 0) break;
        const char *n = t==2?"CONFIG":t==4?"INTERFACE":t==5?"ENDPOINT":t==0x24?"CS_INTERFACE":t==0x25?"CS_ENDPOINT":"?";
        printf("%-13s len=%2d :", n, l);
        for (int j = 0; j < l; j++) printf(" %02x", p[i+j]);
        if (t == 4) printf("   [if=%d alt=%d eps=%d class=%02x/%02x/%02x]", p[i+2], p[i+3], p[i+4], p[i+5], p[i+6], p[i+7]);
        if (t == 5) printf("   [ep=0x%02x attr=0x%02x maxpkt=%d interval=%d]", p[i+2], p[i+3], p[i+4]|(p[i+5]<<8), p[i+6]);
        printf("\n");
        i += l;
    }
    return 0;
}
