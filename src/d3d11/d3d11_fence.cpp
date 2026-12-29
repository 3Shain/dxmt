#include "d3d11_fence.hpp"
#include "d3d11_device_child.hpp"
#include "d3d11_resource.hpp"
#include "util_win32_compat.h"

namespace dxmt {

// Wine exposes private runtime data on resources, not sync objects.
// The Metal event remains the only synchronization primitive.
struct SharedFenceData {
  char tag[8];
  char name[54];
};
static constexpr char fence_tag[8] = "DXMTF01";
static_assert(sizeof(SharedFenceData) == 62);

class MTLD3D11FenceImpl : public MTLD3D11DeviceChild<MTLD3D11Fence> {
public:
  explicit MTLD3D11FenceImpl(MTLD3D11Device *pDevice) :
      MTLD3D11DeviceChild<MTLD3D11Fence>(pDevice) {}

  ~MTLD3D11FenceImpl() {
    if (local_kmt) {
      D3DKMT_DESTROYALLOCATION destroy = {};
      destroy.hDevice = m_parent->GetLocalD3DKMT();
      destroy.hResource = local_kmt;
      D3DKMTDestroyAllocation(&destroy);
    }
  };

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11Fence)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11Query), riid)) {
      WARN("D3D11Fence: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  HRESULT STDMETHODCALLTYPE
  CreateSharedHandle(const SECURITY_ATTRIBUTES *pAttributes, DWORD Access,
                     const WCHAR *Name, HANDLE *pHandle) final {
    InitReturnPtr(pHandle);
    if (!local_kmt)
      return E_INVALIDARG;

    OBJECT_ATTRIBUTES attr = {};
    attr.Length = sizeof(attr);
    attr.SecurityDescriptor = const_cast<SECURITY_ATTRIBUTES*>(pAttributes);

    WCHAR buffer[MAX_PATH];
    UNICODE_STRING name_str;
    if (Name) {
      DWORD session, len, name_len = wcslen(Name);

      ProcessIdToSessionId(GetCurrentProcessId(), &session);
      len = swprintf(buffer, ARRAYSIZE(buffer), L"\\Sessions\\%u\\BaseNamedObjects\\", session);
      memcpy(buffer + len, Name, (name_len + 1) * sizeof(WCHAR));
      name_str.MaximumLength = name_str.Length = (len + name_len) * sizeof(WCHAR);
      name_str.MaximumLength += sizeof(WCHAR);
      name_str.Buffer = buffer;

      attr.ObjectName = &name_str;
      attr.Attributes = OBJ_CASE_INSENSITIVE;
    }

    if (D3DKMTShareObjects(1, &local_kmt, &attr, Access, pHandle)) {
      ERR("D3D11Fence: Failed to create shared handle");
      return E_FAIL;
    }

    return S_OK;
  };

  UINT64 STDMETHODCALLTYPE GetCompletedValue() final {
    return event.signaledValue();
  };

  HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 Value,
                                                 HANDLE Event) final {
    auto shared_event_listener = this->m_parent->GetDXMTDevice().queue().GetSharedEventListener();
    MTLSharedEvent_setWin32EventAtValue(event.handle, shared_event_listener, Event, Value);
    return S_OK;
  };
};

HRESULT
CreateFence(MTLD3D11Device *pDevice, UINT64 InitialValue, D3D11_FENCE_FLAG Flags, REFIID riid, void **ppFence) {
  bool shared = !!(Flags & (D3D11_FENCE_FLAG_SHARED | D3D11_FENCE_FLAG_SHARED_CROSS_ADAPTER));
  auto fence = Com(new MTLD3D11FenceImpl(pDevice));
  fence->event = pDevice->GetMTLDevice().newSharedEvent();
  if (!fence->event)
    return E_FAIL;
  if (shared) {
    if (!(pDevice->GetLocalD3DKMT() & 0xc0000000)) {
      ERR("D3D11Fence: Invalid device handle");
      return E_FAIL;
    }
    SharedFenceData data = {};
    memcpy(data.tag, fence_tag, sizeof(fence_tag));
    MakeUniqueSharedName(data.name);
    D3DKMT_CREATEALLOCATION create = {};
    create.hDevice = pDevice->GetLocalD3DKMT();
    create.pPrivateRuntimeData = &data;
    create.PrivateRuntimeDataSize = sizeof(data);
    create.Flags.StandardAllocation = 1;
    create.NumAllocations = 1;
    D3DDDI_ALLOCATIONINFO2 allocationInfo = {};
    create.pAllocationInfo2 = &allocationInfo;
    D3DKMT_CREATESTANDARDALLOCATION standardAllocation = {};
    create.pStandardAllocation = &standardAllocation;
    standardAllocation.Type = D3DKMT_STANDARDALLOCATIONTYPE_EXISTINGHEAP;
    create.Flags.ExistingSysMem = 1;
    D3DDDI_ALLOCATIONINFO systemMem = {};
    allocationInfo.pSystemMem = &systemMem;
    create.Flags.CreateResource = 1;
    create.Flags.CreateShared = 1;
    create.Flags.NtSecuritySharing = 1;
    if (D3DKMTCreateAllocation2(&create)) {
      ERR("D3D11Fence: Failed to create shared resource");
      return E_FAIL;
    }
    fence->local_kmt = create.hResource;

    mach_port_t mach_port = fence->event.createMachPort();
    if (!mach_port) {
      ERR("D3D11Fence: Failed to create mach port for shared fence");
      return E_FAIL;
    }
    if (!WMTBootstrapRegister(data.name, mach_port)) {
      ERR("D3D11Fence: Failed to register mach port for shared fence");
      return E_FAIL;
    }
  }
  fence->event.signalValue(InitialValue);
  return fence->QueryInterface(riid, ppFence);
}

HRESULT
OpenSharedFence(MTLD3D11Device *pDevice, HANDLE hResource,
                REFIID riid, void **ppFence) {
  InitReturnPtr(ppFence);

  if (reinterpret_cast<uintptr_t>(hResource) & 0xc0000000) {
    WARN("OpenSharedFence: Invalid shared handle type");
    return E_INVALIDARG;
  }

  if (ppFence == nullptr)
    return S_FALSE;

  SharedFenceData data = {};

  D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query = {};
  query.hDevice = pDevice->GetLocalD3DKMT();
  query.hNtHandle = hResource;

  if (D3DKMTQueryResourceInfoFromNtHandle(&query)) {
    WARN(str::format("OpenSharedFence: Failed to query resource: ", hResource));
    return E_INVALIDARG;
  }

  if (query.PrivateRuntimeDataSize != sizeof(data) || query.NumAllocations != 1 ||
      query.TotalPrivateDriverDataSize || query.ResourcePrivateDriverDataSize)
    return E_INVALIDARG;

  auto fence = Com(new MTLD3D11FenceImpl(pDevice));
  D3DDDI_OPENALLOCATIONINFO2 alloc = {};
  D3DKMT_OPENRESOURCEFROMNTHANDLE open = {};
  char dummy;

  open.hDevice = pDevice->GetLocalD3DKMT();
  open.hNtHandle = hResource;
  open.NumAllocations = 1;
  open.pOpenAllocationInfo2 = &alloc;
  open.pPrivateRuntimeData = &data;
  open.PrivateRuntimeDataSize = query.PrivateRuntimeDataSize;
  open.pTotalPrivateDriverDataBuffer = &dummy;
  open.TotalPrivateDriverDataBufferSize = 0;

  if (D3DKMTOpenResourceFromNtHandle(&open)) {
    WARN(str::format("OpenSharedFence: Failed to open resource: ", hResource));
    return E_INVALIDARG;
  }

  // Keep the local resource for CreateSharedHandle, including on an imported fence.
  fence->local_kmt = open.hResource;
  if (open.hSyncObject) {
    D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroySync = {};
    destroySync.hSyncObject = open.hSyncObject;
    D3DKMTDestroySynchronizationObject(&destroySync);
  }
  if (open.hKeyedMutex) {
    D3DKMT_DESTROYKEYEDMUTEX destroyMutex = {};
    destroyMutex.hKeyedMutex = open.hKeyedMutex;
    D3DKMTDestroyKeyedMutex(&destroyMutex);
  }

  if (open.hSyncObject || open.hKeyedMutex || memcmp(data.tag, fence_tag, sizeof(fence_tag)) || data.name[53] ||
      strncmp(data.name, "DXMT_shared_resource_", 21) ||
      strspn(data.name + 21, "0123456789abcdef") != 32)
    return E_INVALIDARG;

  mach_port_t mach_port;
  if (!WMTBootstrapLookUp(data.name, &mach_port)) {
    ERR("OpenSharedFence: Failed to look up mach port");
    return E_INVALIDARG;
  }

  fence->event = pDevice->GetMTLDevice().newSharedEventWithMachPort(mach_port);
  if (!fence->event)
    return E_FAIL;

  return fence->QueryInterface(riid, ppFence);
}

} // namespace dxmt
