/* SPDX-License-Identifier: MIT */
#define EXPORT __declspec(dllexport)
#define CALL __stdcall

/* On x86 the production reader deliberately looks up the undecorated SDK names. */
#ifdef _M_IX86
#pragma comment(linker, "/export:JLINK_EMU_SelectByUSBSN=_JLINK_EMU_SelectByUSBSN@4")
#pragma comment(linker, "/export:JLINK_Open=_JLINK_Open@0")
#pragma comment(linker, "/export:JLINK_Close=_JLINK_Close@0")
#pragma comment(linker, "/export:JLINK_GetSN=_JLINK_GetSN@4")
#pragma comment(linker, "/export:JLINK_SetSpeed=_JLINK_SetSpeed@4")
#pragma comment(linker, "/export:JLINK_TIF_Select=_JLINK_TIF_Select@4")
#pragma comment(linker, "/export:JLINK_Connect=_JLINK_Connect@0")
#pragma comment(linker, "/export:JLINK_ExecCommand=_JLINK_ExecCommand@12")
#pragma comment(linker, "/export:JLINK_EMU_GetProductName=_JLINK_EMU_GetProductName@8")
#pragma comment(linker, "/export:JLINK_RTTERMINAL_Control=_JLINK_RTTERMINAL_Control@8")
#pragma comment(linker, "/export:JLINK_RTTERMINAL_Read=_JLINK_RTTERMINAL_Read@12")
#pragma comment(linker, "/export:JLINK_RTTERMINAL_Write=_JLINK_RTTERMINAL_Write@12")
#endif

EXPORT int CALL JLINK_EMU_SelectByUSBSN(unsigned int serial)
{
    (void)serial;
    return -1;
}

EXPORT const char *CALL JLINK_Open(void)
{
#ifdef MOCK_FALLBACK
    return "RTT TEST: Unicode PATH mock probe opened";
#else
    return "RTT TEST: sibling mock probe opened";
#endif
}

EXPORT void CALL JLINK_Close(void) {}

EXPORT int CALL JLINK_GetSN(unsigned int *serial)
{
    (void)serial;
    return -1;
}

EXPORT void CALL JLINK_SetSpeed(unsigned int speed) { (void)speed; }

EXPORT int CALL JLINK_TIF_Select(int interface)
{
    (void)interface;
    return -1;
}

EXPORT int CALL JLINK_Connect(void) { return -1; }

EXPORT int CALL JLINK_ExecCommand(const char *input, char *output, int size)
{
    (void)input;
    (void)output;
    (void)size;
    return -1;
}

EXPORT void CALL JLINK_EMU_GetProductName(char *output, int size)
{
    (void)output;
    (void)size;
}

EXPORT int CALL JLINK_RTTERMINAL_Control(int command, void *data)
{
    (void)command;
    (void)data;
    return -1;
}

EXPORT int CALL JLINK_RTTERMINAL_Read(int channel, char *data, int length)
{
    (void)channel;
    (void)data;
    (void)length;
    return -1;
}

EXPORT int CALL JLINK_RTTERMINAL_Write(int channel, const char *data, int length)
{
    (void)channel;
    (void)data;
    (void)length;
    return -1;
}
