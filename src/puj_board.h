#pragma once
static BOOLEAN PujBoardMatches(void)
{
    WCHAR product[64] = {0};
    UNICODE_STRING result;
    RtlInitEmptyUnicodeString(&result, product, sizeof(product));
    RTL_QUERY_REGISTRY_TABLE query[2] = {0};
    query[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    query[0].Name = (PWSTR)L"SystemProductName";
    query[0].EntryContext = &result;
    query[0].DefaultType = REG_SZ << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT;
    NTSTATUS status = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE,
                    L"\\Registry\\Machine\\HARDWARE\\DESCRIPTION\\System\\BIOS", query, NULL, NULL);
    UNICODE_STRING expected = RTL_CONSTANT_STRING(L"Pujjogatwin");
    return NT_SUCCESS(status) && RtlEqualUnicodeString(&result, &expected, TRUE);
}

