/**
 * @file jlink_lib.c
 * @brief jlink library 加载
 * @author simon.xiaoapeng (simon.xiaoapeng@gmail.com)
 * @date 2025-12-30
 * 
 * @copyright Copyright (c) 2025  simon.xiaoapeng@gmail.com
 * 
 */

#include <stdio.h>

#ifdef _WIN32
    #include <windows.h>
    #define DYNLIB_HANDLE HMODULE
    typedef wchar_t dynlib_path_char;
    #define DYNLIB_OPEN(path) LoadLibraryW(path)
    #define DYNLIB_GET(handle, name) GetProcAddress(handle, name)
    #define DYNLIB_CLOSE(handle) FreeLibrary(handle)
#else
    #include <dlfcn.h>
    #define DYNLIB_HANDLE void*
    typedef char dynlib_path_char;
    #define DYNLIB_OPEN(path) dlopen(path, RTLD_LAZY)
    #define DYNLIB_GET(handle, name) dlsym(handle, name)
    #define DYNLIB_CLOSE(handle) dlclose(handle)
#endif

#ifdef _WIN32
  #define JLINK_CALL __stdcall
#else
  #define JLINK_CALL
#endif

static int  (JLINK_CALL *jlink_emu_select_by_usbsn)(unsigned int usbsn);
static const char *(JLINK_CALL *jlink_open)(void);
static void (JLINK_CALL *jlink_close)(void);
static int  (JLINK_CALL *jlink_get_sn)(unsigned int *sn);
static void (JLINK_CALL *jlink_set_speed)(unsigned int speed);
static int  (JLINK_CALL *jlink_tif_select)(int tif);
static int  (JLINK_CALL *jlink_connect)(void);
static int  (JLINK_CALL *jlink_exec_command)(const char *in, char *out, int size);
static void (JLINK_CALL *jlink_emu_get_product_name)(char *out, int size);
static int  (JLINK_CALL *jlink_rtterminal_control)(int cmd, void *data);
static int  (JLINK_CALL *jlink_rtterminal_read)(int channel, char *data, int len);
static int  (JLINK_CALL *jlink_rtterminal_write)(int channel, const char *data, int len);
 
static DYNLIB_HANDLE jlink_lib_handle = NULL;

int JLINK_EMU_SelectByUSBSN(unsigned int usbsn){
    if(jlink_emu_select_by_usbsn){
        return jlink_emu_select_by_usbsn(usbsn);
    }
    return -1;
}

const char *JLINK_Open(void){
    if(jlink_open){
        return jlink_open();
    }
    return "J-Link Open function is unavailable";
}

void JLINK_Close(void){
    if(jlink_close){
        jlink_close();
    }
}

int JLINK_GetSN(unsigned int *sn){
    if(jlink_get_sn){
        return jlink_get_sn(sn);
    }
    return -1;
}

void JLINK_SetSpeed(unsigned int speed){
    if(jlink_set_speed){
        jlink_set_speed(speed);
    }
}
int JLINK_TIF_Select(int tif){
    if(jlink_tif_select){
        return jlink_tif_select(tif);
    }
    return -1;
}

int JLINK_Connect(void){
    if(jlink_connect){
        return jlink_connect();
    }
    return -1;
}

int JLINK_ExecCommand(const char *in, char *out, int size){
    if(jlink_exec_command){
        return jlink_exec_command(in, out, size);
    }
    return -1;
}

void JLINK_EMU_GetProductName(char *out, int size){
    if(jlink_emu_get_product_name){
        jlink_emu_get_product_name(out, size);
    }
}

int JLINK_RTTERMINAL_Control(int cmd, void *data){
    if(jlink_rtterminal_control){
        return jlink_rtterminal_control(cmd, data);
    }
    return -1;
}



int JLINK_RTTERMINAL_Read(int channel, char *data, int len){
    if(jlink_rtterminal_read){
        return jlink_rtterminal_read(channel, data, len);
    }
    return -1;
}
int JLINK_RTTERMINAL_Write(int channel, const char *data, int len){
    if(jlink_rtterminal_write){
        return jlink_rtterminal_write(channel, data, len);
    }
    return -1;
}


extern const dynlib_path_char *jlink_find_lib_path(void);

int jlink_lib_init(void){
    const dynlib_path_char *lib_path = jlink_find_lib_path();
    if(!lib_path){
        /* 提醒客户 jlink 库未找到 */
        printf("jlink library not found.\n");
        return -1;
    }
    jlink_lib_handle = DYNLIB_OPEN(lib_path);
    if(!jlink_lib_handle){
        return -1;
    }

    jlink_emu_select_by_usbsn = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_EMU_SelectByUSBSN");
    jlink_open = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_Open");
    jlink_close = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_Close");
    jlink_get_sn = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_GetSN");
    jlink_set_speed = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_SetSpeed");
    jlink_tif_select = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_TIF_Select");
    jlink_connect = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_Connect");
    jlink_exec_command = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_ExecCommand");
    jlink_emu_get_product_name = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_EMU_GetProductName");
    jlink_rtterminal_control = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_RTTERMINAL_Control");
    jlink_rtterminal_read = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_RTTERMINAL_Read");
    jlink_rtterminal_write = (void*) DYNLIB_GET(jlink_lib_handle, "JLINK_RTTERMINAL_Write");

    if( !jlink_emu_select_by_usbsn || !jlink_open || 
        !jlink_close || !jlink_get_sn || !jlink_set_speed || !jlink_tif_select || 
        !jlink_connect || !jlink_exec_command || !jlink_emu_get_product_name || 
        !jlink_rtterminal_control || !jlink_rtterminal_read || !jlink_rtterminal_write){
        return -1;
    }

    return 0;
}

void jlink_lib_deinit(void){
    if(jlink_lib_handle){
        DYNLIB_CLOSE(jlink_lib_handle);
        jlink_lib_handle = NULL;
    }
}


