#include <stddef.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <orbis/CommonDialog.h>
#include <orbis/MsgDialog.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/libkernel.h>

#ifndef APP_LOG
#define APP_LOG "/data/NXHW00001-launch.log"
#define APP_ENTRY "01.02 main entered"
#define BUILD_MESSAGE hello_message
#endif
extern void BUILD_MESSAGE(char *);
#ifdef FF_VIDEO
#include <string.h>
extern int ff_present_startup(void);
#endif
int record_status(const char *stage, int result) {
    int fd = open(APP_LOG, O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (fd >= 0) {
        size_t len = 0;
        while (stage[len]) ++len;
        write(fd, stage, len);
        char suffix[] = " 0x00000000\n";
        const char digits[] = "0123456789abcdef";
        for (unsigned i = 0; i < 8; ++i)
            suffix[10 - i] = digits[((uint32_t)result >> (4 * i)) & 15];
        write(fd, suffix, sizeof(suffix) - 1);
        close(fd);
    }
    return result;
}

/* Match ps4-kit: let the shell close the foreground app. */
__attribute__((noreturn)) static void finish_probe(int code) {
    record_status("requesting shell exit", code);
    int rc = sceSystemServiceLoadExec("exit", NULL);
    record_status("shell exit returned", rc);
    /* A successful request may take time. Never fall through to libc exit. */
    for (unsigned i = 0; i < 100; ++i) sceKernelUsleep(100000);
    record_status("shell exit timeout, using _exit", code);
    _exit(code);
}

int main(void) {
    record_status(APP_ENTRY, 0);
    char text[32] = {0};
    BUILD_MESSAGE(text);
    record_status(text, 0);
#ifdef FF_VIDEO
    if (!strcmp(text,"PASS: UE 1080p startup")) {
        int shown=ff_present_startup();
        strcpy(text,shown ? "PASS: 6 startup frames shown" : "FAIL: PS4 video output");
        record_status(text,0);
    }
#endif
    if (record_status("load dialog module", sceSysmoduleLoadModule(ORBIS_SYSMODULE_MESSAGE_DIALOG)) < 0 ||
        record_status("common dialog init", sceCommonDialogInitialize()) < 0 ||
        record_status("message dialog init", sceMsgDialogInitialize()) < 0) finish_probe(1);
    OrbisMsgDialogUserMessageParam user = {0};
    user.msg = text;
    user.buttonType = ORBIS_MSG_DIALOG_BUTTON_TYPE_OK;
    OrbisMsgDialogParam dialog = {0};
    dialog.baseParam.size = sizeof(dialog.baseParam);
    dialog.baseParam.magic = ORBIS_COMMON_DIALOG_MAGIC_NUMBER + (uintptr_t)&dialog.baseParam;
    dialog.size = sizeof(dialog);
    dialog.mode = ORBIS_MSG_DIALOG_MODE_USER_MSG;
    dialog.userMsgParam = &user;
    int code = 0;
    if (record_status("message dialog open", sceMsgDialogOpen(&dialog)) < 0) {
        code = 2;
    } else {
        int previous = -1;
        for (;;) {
            int status = sceMsgDialogUpdateStatus();
            if (status != previous) record_status("dialog status", status);
            previous = status;
            if (status == ORBIS_COMMON_DIALOG_STATUS_FINISHED) {
                OrbisMsgDialogResult result = {0};
                record_status("reading dialog result", 0);
                if (record_status("dialog result", sceMsgDialogGetResult(&result)) < 0)
                    code = 3;
                break;
            }
            if (status != ORBIS_COMMON_DIALOG_STATUS_RUNNING &&
                status != ORBIS_COMMON_DIALOG_STATUS_INITIALIZED) {
                code = 4;
                break;
            }
            sceKernelUsleep(16000);
        }
    }
    record_status("terminating message dialog", 0);
    if (record_status("message dialog terminated", sceMsgDialogTerminate()) < 0)
        code = 5;
    finish_probe(code);
}
