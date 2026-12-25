#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX

#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <cstdio>
#include <vector>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")

static void Hex(const char* tag, const BYTE* p, int n) {
    printf("%s", tag);
    for (int i = 0; i < n; ++i) printf(" %02x", p[i]);
    printf("\n");
}

int main() {
    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO di = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) { printf("SetupDi 打开失败\n"); return 1; }

    SP_DEVICE_INTERFACE_DATA did{};
    did.cbSize = sizeof(did);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(di, nullptr, &guid, i, &did); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(di, &did, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* det = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &did, det, need, nullptr, nullptr)) continue;

        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES att{};
        att.Size = sizeof(att);
        if (!HidD_GetAttributes(h, &att) || att.VendorID != 0x372e || att.ProductID != 0x1026) {
            CloseHandle(h);
            continue;
        }

        PHIDP_PREPARSED_DATA prep = nullptr;
        HIDP_CAPS caps{};
        USHORT nIds = 0;
        if (HidD_GetPreparsedData(h, &prep)) {
            HidP_GetCaps(prep, &caps);
            HidP_GetValueCaps(HidP_Feature, nullptr, &nIds, prep);
            HidD_FreePreparsedData(prep);
        }
        printf("\n路径: %ls\n  FeatureReportByteLength=%u Input=%u Output=%u FeatureCaps=%u\n",
               det->DevicePath, caps.FeatureReportByteLength, caps.InputReportByteLength,
               caps.OutputReportByteLength, nIds);

        if (caps.FeatureReportByteLength > 0) {
            int len = caps.FeatureReportByteLength;
            std::vector<BYTE> b(len, 0);
            b[0] = 3;
            BOOL ok = HidD_GetFeature(h, b.data(), len);
            printf("  GetFeature(len=%d) -> %s\n", len, ok ? "OK" : "FAIL");
            if (ok) Hex("   read:", b.data(), len < 24 ? len : 24);

            BYTE frame[63] = {0};
            frame[1] = 0x50; frame[2] = 0x00; frame[3] = 0x00; frame[4] = 0x4f; frame[5] = 0x81;
            BYTE sum = 0;
            for (int k = 1; k < 63; ++k) sum = (BYTE)(sum + frame[k]);
            frame[0] = sum;

            std::vector<BYTE> out(len, 0);
            out[0] = 3;
            /* 帧固定 63 字节，报告长度不足 64 时不能整段拷贝，否则堆越界 */
            if (len >= 64) {
                memcpy(out.data() + 1, frame, 63);
                BOOL w = HidD_SetFeature(h, out.data(), len);
                printf("  SetFeature(len=%d) -> %s\n", len, w ? "OK" : "FAIL");
                Sleep(80);
                std::vector<BYTE> in(len, 0);
                in[0] = 3;
                BOOL r = HidD_GetFeature(h, in.data(), len);
                printf("  GetFeature 应答 -> %s\n", r ? "OK" : "FAIL");
                if (r) Hex("   reply:", in.data(), len < 24 ? len : 24);
            } else {
                printf("  SetFeature skipped: report len=%d < 64\n", len);
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(di);
    return 0;
}
