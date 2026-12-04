// Forces the QUAD-CAPTURE to re-enumerate (like an unplug/replug) for testing.
#include <stdio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/IOCFPlugIn.h>
int main(void) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice"); int vid = 0x0582, pid = 0x012f;
    CFDictionarySetValue(m, CFSTR("idVendor"), CFNumberCreate(NULL, kCFNumberIntType, &vid));
    CFDictionarySetValue(m, CFSTR("idProduct"), CFNumberCreate(NULL, kCFNumberIntType, &pid));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, m);
    if (!svc) { printf("not found\n"); return 1; }
    IOCFPlugInInterface **plug; SInt32 sc; IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &sc);
    IOUSBDeviceInterface650 **dev; (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&dev);
    IOReturn r = (*dev)->USBDeviceOpen(dev); printf("open 0x%x\n", r);
    r = (*dev)->USBDeviceReEnumerate(dev, 0); printf("reenumerate 0x%x\n", r);
    return 0;
}
