/* SPDX-License-Identifier: MPL-2.0 */
#include <exec/execbase.h>
#include <exec/memory.h>
#include <dos/dosextens.h>
#include <dos/dostags.h>
#include <intuition/intuition.h>
#include <workbench/startup.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/intuition.h>

#define REPORT "RAM:NvidiaCheck.txt"
#define DOWNLOAD_LOG "RAM:NvidiaDownload.txt"
#define RELEASE "https://github.com/AmigaPorts/nvidia.card/releases/latest/download/nvidia.card.lha"
#define DRIVER "nvidia.card"
#define STAGE DRIVER ".new"

static const char version[] __attribute__((used)) = VERSION_STRING;
struct ExecBase* SysBase;
struct DosLibrary* DOSBase;
struct IntuitionBase* IntuitionBase;

static LONG ask(const char* body, const char* buttons, const char* value)
{
    struct EasyStruct request = {
        .es_StructSize = sizeof(request),
        .es_Title = (STRPTR)"NvidiaSetup",
        .es_TextFormat = (STRPTR)body,
        .es_GadgetFormat = (STRPTR)buttons
    };
    return EasyRequestArgs(NULL, &request, NULL, (APTR)&value);
}

static BOOL exists(const char* name)
{
    BPTR lock = Lock((CONST_STRPTR)name, ACCESS_READ);
    if (!lock) {
        return FALSE;
    }
    UnLock(lock);
    return TRUE;
}

static BOOL available(const char* name)
{
    return !exists(name) && IoErr() == ERROR_OBJECT_NOT_FOUND;
}

static BOOL run(BPTR log, const char* command)
{
    if (FPrintf(log, (CONST_STRPTR)"\n%s\n", (ULONG)command) < 0 || !Flush(log)) {
        return FALSE;
    }

    BPTR input = Open("NIL:", MODE_OLDFILE);
    if (!input) {
        return FALSE;
    }
    struct TagItem tags[] = {
        {SYS_Input, input}, {SYS_Output, log}, {SYS_UserShell, FALSE},
        {NP_StackSize, 131072}, {TAG_DONE, 0}
    };
    LONG result = SystemTagList((CONST_STRPTR)command, tags);
    Close(input);
    FPrintf(log, (CONST_STRPTR)"Return code %ld\n", result);
    return Flush(log) && result == RETURN_OK;
}

static BOOL tests(BOOL include3d)
{
    BPTR log = Open(REPORT, MODE_NEWFILE);
    if (!log) {
        return FALSE;
    }
    FPrintf(log, (CONST_STRPTR)"%s\n", (ULONG)version);
    BOOL pci = run(log, "Nvidia/NvidiaInfo PCI");
    BOOL status = run(log, "Nvidia/NvidiaControl CHECK");
    // Record disk versions without opening or initializing extra GL backends.
    if (exists("C:Version")) {
        run(log, "C:Version LIBS:Picasso96/nvidia.card FILE FULL");
        run(log, "C:Version LIBS:rtg3d.library FILE FULL");
        run(log, "C:Version LIBS:minigl.library FILE FULL");
        run(log, "C:Version LIBS:ogles2.library FILE FULL");
        run(log, "C:Version LIBS:ogles3.library FILE FULL");
    }

    BOOL drawing = run(log, "Nvidia/NvidiaControl CHECK2D");
    BOOL pens = run(log, "Nvidia/NvidiaControl CHECKPENS");
    BOOL ok = pci && status && drawing && pens;
    if (include3d && ok) {
        ok = run(log, "Nvidia/NvidiaControl CHECK3D");
    } else {
        FPuts(log, include3d ? "3D skipped after failed checks.\n" : "3D not requested.\n");
    }
    return Close(log) && ok;
}

// Verify the whole staged image before moving either file into place.
static BOOL matches(const char* name, const UBYTE* data, LONG size)
{
    BPTR file = Open((CONST_STRPTR)name, MODE_OLDFILE);
    if (!file) {
        return FALSE;
    }
    UBYTE buffer[1024];
    LONG offset = 0;
    while (offset < size) {
        LONG bytes = size - offset;
        if (bytes > (LONG)sizeof(buffer)) {
            bytes = sizeof(buffer);
        }
        if (Read(file, buffer, bytes) != bytes) {
            break;
        }
        for (LONG i = 0; i < bytes; ++i) {
            if (buffer[i] != data[offset + i]) {
                Close(file);
                return FALSE;
            }
        }
        offset += bytes;
    }
    BOOL ok = offset == size && Read(file, buffer, 1) == 0;
    Close(file);
    return ok;
}

static const char* driverVersion(const UBYTE* data, LONG size)
{
    // Keep the search pattern out of the launcher's own AmigaDOS version tags.
    static const char prefix[] = "VER: nvidia.card ";
    if (size < 4 || data[0] || data[1] || data[2] != 3 || data[3] != 0xf3) {
        return NULL;
    }
    for (LONG i = 4; i + (LONG)sizeof(prefix) < size; ++i) {
        if (data[i] != '$') {
            continue;
        }
        LONG n = 0;
        while (prefix[n] && data[i + 1 + n] == prefix[n]) {
            ++n;
        }
        if (!prefix[n]) {
            ++n;
            while (i + n < size && n < 80) {
                unsigned c = data[i + n++];
                if (!c) {
                    return (const char*)data + i + 6;
                }
                if (c < 32 || c > 126) {
                    break;
                }
            }
        }
    }
    return NULL;
}

static void installImage(const UBYTE* data, LONG size, const char* name)
{
    if (matches(DRIVER, data, size)) {
        ask("%s\nis already installed on disk.", "OK", name);
        return;
    }
    BOOL previous = exists(DRIVER);
    if ((!previous && IoErr() != ERROR_OBJECT_NOT_FOUND) || !available(STAGE)) {
        ask("Check LIBS:Picasso96 and any existing " STAGE " file.", "OK", NULL);
        return;
    }
    char backup[] = DRIVER ".bak00";
    if (previous) {
        unsigned n;
        for (n = 0; n < 100; ++n) {
            backup[sizeof(backup) - 3] = '0' + n / 10;
            backup[sizeof(backup) - 2] = '0' + n % 10;
            if (available(backup)) {
                break;
            }
        }
        if (n == 100) {
            ask("No free backup name in LIBS:Picasso96.", "OK", NULL);
            return;
        }
    }
    if (!ask("Install %s\nin LIBS:Picasso96?\nAn existing driver will be backed up.\nReboot manually after installation.",
            "Install|Cancel", name)) {
        return;
    }

    BPTR stage = Open(STAGE, MODE_NEWFILE);
    if (!stage) {
        ask("Cannot create " STAGE " in LIBS:Picasso96.", "OK", NULL);
        return;
    }
    LONG written = Write(stage, (APTR)data, size);
    if (!Close(stage) || written != size || !matches(STAGE, data, size) ||
        !SetProtection(STAGE, 0) || (previous && !Rename(DRIVER, (CONST_STRPTR)backup))) {
        DeleteFile(STAGE);
        ask("Installation stopped. The previous driver is unchanged.", "OK", NULL);
        return;
    }
    if (!Rename(STAGE, DRIVER)) {
        if (previous && !Rename((CONST_STRPTR)backup, DRIVER)) {
            ask("Restore LIBS:Picasso96/%s as " DRIVER " before rebooting.", "OK", backup);
            return;
        }
        DeleteFile(STAGE);
        ask("Installation failed. No driver change.", "OK", NULL);
        return;
    }
    if (previous) {
        ask("Installed. Reboot to activate.\nBackup in LIBS:Picasso96/%s", "OK", backup);
    } else {
        ask("Installed. Reboot to activate.", "OK", NULL);
    }
}

static void install(void)
{
    BPTR file = Open("Libs/Picasso96/" DRIVER, MODE_OLDFILE);
    if (!file) {
        ask("Extract the entire archive including Libs/Picasso96/" DRIVER ".", "OK", NULL);
        return;
    }
    LONG size = -1;
    if (Seek(file, 0, OFFSET_END) >= 0) {
        size = Seek(file, 0, OFFSET_BEGINNING);
    }
    UBYTE* data = size > 0 && size <= 4 * 1024 * 1024 ? AllocVec(size, MEMF_PUBLIC) : NULL;
    const char* name = data && Read(file, data, size) == size ? driverVersion(data, size) : NULL;
    Close(file);
    BPTR target = Lock("LIBS:Picasso96", ACCESS_READ);
    if (!name || !target) {
        ask(name ? "Install Picasso96 before installing the driver." : "Cannot read a valid " DRIVER " from this package.",
            "OK", NULL);
    } else {
        BPTR old = CurrentDir(target);
        installImage(data, size, name);
        CurrentDir(old);
    }
    UnLock(target);
    FreeVec(data);
}

// Extract each download into a new drawer. Never reuse stale tools after a failed download.
static BOOL download(void)
{
    if (!exists("C:curl") || !exists("C:LhA")) {
        ask("Online updates require C:curl with HTTPS and C:LhA.\nYou can still test and install the extracted release.",
            "OK", NULL);
        return FALSE;
    }
    char drawer[] = "RAM:Nvidia00";
    BPTR dir = 0;
    for (unsigned n = 0; n < 100 && !dir; ++n) {
        drawer[sizeof(drawer) - 3] = '0' + n / 10;
        drawer[sizeof(drawer) - 2] = '0' + n % 10;
        dir = CreateDir((CONST_STRPTR)drawer);
    }
    if (!dir) {
        ask("Cannot create a download drawer in RAM:.", "OK", NULL);
        return FALSE;
    }

    BPTR old = CurrentDir(dir);
    BPTR log = Open(DOWNLOAD_LOG, MODE_NEWFILE);
    BOOL ok = log && run(log, "C:curl -q -fsSL --proto =https --proto-redir =https --max-time 180 -o driver.lha " RELEASE)
        && run(log, "C:LhA x driver.lha Nvidia/NvidiaInfo Nvidia/NvidiaControl Libs/Picasso96/nvidia.card")
        && exists("Nvidia/NvidiaInfo") && exists("Nvidia/NvidiaControl")
        && exists("Libs/Picasso96/" DRIVER);
    if (log) {
        Close(log);
    }
    if (!ok) {
        UnLock(CurrentDir(old));
        ask("Download or extraction failed.\nSee " DOWNLOAD_LOG ".", "OK", NULL);
        return FALSE;
    }
    UnLock(old);
    return TRUE;
}

static LONG setup(BOOL shell)
{
    if (shell) {
        LONG options[] = {0};
        struct RDArgs* args = ReadArgs("TEST/S", options, NULL);
        if (!args) {
            return RETURN_ERROR;
        }
        FreeArgs(args);
        if (options[0]) {
            return tests(TRUE) ? RETURN_OK : RETURN_ERROR;
        }
    }

    BOOL latest = FALSE;
    for (;;) {
        LONG choice = ask("Test the running driver or install this package.\n%s\nTests save a report in " REPORT ".",
            "Test|Download & test|Install|Quit", latest ? "Using the downloaded release." : "Using the extracted release.");
        if (!choice) {
            return RETURN_OK;
        }
        if (choice == 3) {
            install();
            continue;
        }
        if (choice == 2) {
            if (!download()) {
                continue;
            }
            latest = TRUE;
        }
        LONG mode = ask("The 3D test draws offscreen. Save open work first.\nA new report replaces " REPORT ".",
            "All tests|Skip 3D|Cancel", NULL);
        if (mode) {
            BOOL ok = tests(mode == 1);
            ask(ok ? "Checks completed.\nSend " REPORT " to the developer." :
                "Some checks failed.\nSend " REPORT " to the developer.", "OK", NULL);
        }
    }
}

LONG __attribute__((used, section(".text.entry"))) _start(void)
{
    SysBase = *(struct ExecBase**)4;
    struct Process* process = (APTR)SysBase->ThisTask;
    struct Message* message = NULL;
    if (!process->pr_CLI) {
        WaitPort(&process->pr_MsgPort);
        message = GetMsg(&process->pr_MsgPort);
    }

    LONG result = RETURN_FAIL;
    DOSBase = (APTR)OpenLibrary("dos.library", 37);
    IntuitionBase = (APTR)OpenLibrary("intuition.library", 37);
    if (DOSBase && IntuitionBase) {
        BPTR package = Lock("PROGDIR:", ACCESS_READ);
        if (package) {
            BPTR old = CurrentDir(package);
            result = setup(!message);
            UnLock(CurrentDir(old));
        }
    }
    if (IntuitionBase) {
        CloseLibrary((struct Library*)IntuitionBase);
    }
    if (DOSBase) {
        CloseLibrary((struct Library*)DOSBase);
    }
    if (message) {
        Forbid();
        ReplyMsg(message);
    }
    return result;
}
