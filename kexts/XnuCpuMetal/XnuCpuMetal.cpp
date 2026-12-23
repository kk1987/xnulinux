// SPDX-License-Identifier: APSL-2.0
// XnuCpuMetal: the hosted macOS's Metal device, as a kext of the kernel collection (written for xnulinux, clean room).
// Metal.framework finds GPUs by watching IOServiceMatching("IOAccelerator") and loads the plugin bundle named by the service's
// MetalPluginName from /Library/GPUBundles, taking MetalPluginClassName (an IOGPUMetalDevice subclass) as the device class.
// XnuCpuMetalDevice runs its work in the calling process (Metal -> metal2vulkan -> Mesa), so the service is only a registry
// entry. It sits on the device tree's sgx node: System Information describes the GPU from that node's first child.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <mach/kmod.h>

// IOGraphicsFamily's abstract accelerator class; scripts/kclink fills the subclass's vtable from it (the JSON's "vtable").
class IOAccelerator : public IOService {
	OSDeclareAbstractStructors(IOAccelerator)
};

class IOSurface;
class IOSurfaceRoot;
IOSurface *ioSurfaceLookup(IOSurfaceRoot *, uint32_t, task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");	// retained
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");

class XnuCpuMetalAccelerator : public IOAccelerator {
	OSDeclareDefaultStructors(XnuCpuMetalAccelerator)
public:
	bool start(IOService *provider) override;
	IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};

OSDefineMetaClassAndStructors(XnuCpuMetalAccelerator, IOAccelerator)

bool XnuCpuMetalAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	setProperty("MetalPluginName", "XnuCpuMetal");
	setProperty("MetalPluginClassName", "XnuCpuMetalDevice");
	// Accelerated OpenGL is Apple's renderer on top of the Metal device
	setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	// No "Removable" / "SafeEjectRequested": Metal (-[MTLIOAccelService initWithAcceleratorPort:deviceClass:]) skips
	// a service on which either is present at all, whatever the value.
	{
		// the host GPU's name (the node's "model") and its PCI vendor
		char name[64] = "XnuCpuMetal (lavapipe)";
		OSData *m = OSDynamicCast(OSData, provider->getProperty("model"));
		if (m && m->getLength() > 1 && m->getLength() <= sizeof(name)) {
			memcpy(name, m->getBytesNoCopy(), m->getLength());
			name[sizeof(name) - 1] = 0;
		}
		setProperty("model", name);
		uint32_t vendor = !strncmp(name, "NVIDIA", 6) ? 0x10de : !strncmp(name, "AMD", 3) ? 0x1002 :
		    !strncmp(name, "Intel", 5) ? 0x8086 : !strncmp(name, "Apple", 5) ? 0x106b : 0;
		if (vendor) setProperty("vendor-id", &vendor, sizeof(vendor));
	}
	// The GPU bridge's user client (kexts/XnuDrm) hangs off this service: the sandbox's system-graphics rules let
	// processes that draw open user clients of an IOAccelerator ((iokit-connection "IOAccelerator")), whatever their class.
	setProperty("IOUserClientClass", "AGXDeviceUserClient");
	registerService();
	IOLog("xnucpumetal: Metal accelerator published on %s\n", provider->getName());
	return true;
}

// "XnuSurfaceMap" (task, surface id, IOMemoryMap **, uint64_t *): the surface's pages mapped into the task and where its
// first plane starts in them, for the bridge's user client (kexts/XnuDrm). IOSurface gives a process no address for a
// protected surface; the device draws in the process.
IOReturn XnuCpuMetalAccelerator::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
	if (!name->isEqualTo("XnuSurfaceMap")) return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
	task_t task = static_cast<task_t>(p1);
	OSDictionary *match = serviceMatching("IOSurfaceRoot");
	IOService *root = match ? copyMatchingService(match) : nullptr;
	OSSafeReleaseNULL(match);
	if (!root) return kIOReturnNotFound;
	IOSurface *surface = ioSurfaceLookup(reinterpret_cast<IOSurfaceRoot *>(root), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p2)), task);
	root->release();
	if (!surface) return kIOReturnNotFound;
	IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
	IOMemoryMap *map = memory ? memory->createMappingInTask(task, 0, kIOMapAnywhere) : nullptr;
	uint64_t offset = ioSurfacePlaneCount(surface) ? ioSurfacePlaneOffset(surface, 0) : ioSurfaceBaseOffset(surface);
	reinterpret_cast<OSObject *>(surface)->release();
	if (!map) return kIOReturnVMError;
	*static_cast<IOMemoryMap **>(p3) = map;
	*static_cast<uint64_t *>(p4) = offset;
	return kIOReturnSuccess;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
