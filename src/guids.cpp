/*++
    guids.cpp - single translation unit that instantiates all GUIDs.

    Defining INITGUID before the GUID-declaring headers makes DEFINE_GUID emit
    the actual symbol definitions (CLSID_PortWaveRT, IID_IMiniport*, the KS
    category/nodetype/property-set GUIDs, etc.) here instead of extern refs.
    Must be compiled exactly once; everywhere else the headers see them extern.
--*/
#include <ntddk.h>
#include <wdm.h>
#include <windef.h>

#define INITGUID
#include <initguid.h>
#include <portcls.h>
#include <ksmedia.h>
#include <wdmguid.h>   // GUID_BUS_INTERFACE_STANDARD (PCI config access)
