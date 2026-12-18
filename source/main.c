#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <gccore.h>
#include <wiiuse/wpad.h>
#include <ogc/isfs.h>
#include <fat.h>
#include <wiiupdate.h>

#include "controller.h"
#include "netconfig.h"
#include "onscreen_keyboard.h"

#define PROFILE_DIR           "sd:/wii/dns-switcher"
#define PROFILE_PATH          "sd:/wii/dns-switcher/profiles.txt"
#define SETTINGS_PATH         "sd:/wii/dns-switcher/settings.txt"
#define BACKUP_PATH           "sd:/wii/dns-switcher/config.dat.bak"
#define ORIGINAL_PATH         "sd:/wii/dns-switcher/config.dat.orig"
#define MAX_PROFILES          12
#define DEFAULT_SECONDARY_DNS "1.1.1.1"
#define ERR_BACKUP_FAILED     -1000 /* not an ISFS code: SD backup could not be written */

static void *xfb = NULL;
static GXRModeObj *rmode = NULL;

typedef struct {
    char name[33];
    char dns[16];
    char dns2[16]; // empty -> DEFAULT_SECONDARY_DNS
} DnsProfile;

static DnsProfile profiles[MAX_PROFILES];
static int profileCount = 0;

static const char *TargetName(int target)
{
    static const char *names[] = {"All configured connection slots", "Connection slot 1", "Connection slot 2",
                                  "Connection slot 3"};
    if (target < 0 || target > 3) target = 0;
    return names[target];
}

static int LoadTarget(void)
{
    FILE *f = fopen(SETTINGS_PATH, "r");
    if (!f) return 0;
    int target = 0;
    int ok = fscanf(f, "target=%d", &target) == 1 && target >= 0 && target <= 3;
    fclose(f);
    return ok ? target : 0;
}

static void SaveTarget(int target)
{
    mkdir("sd:/wii", 0777);
    mkdir(PROFILE_DIR, 0777);
    FILE *f = fopen(SETTINGS_PATH, "w");
    if (!f) return;
    fprintf(f, "target=%d\n", target);
    fclose(f);
}

static bool ParseIpv4(const char *text, u8 out[4])
{
    unsigned v[4];
    char tail;
    if (sscanf(text, "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &tail) != 4) return false;
    for (int i = 0; i < 4; ++i) {
        if (v[i] > 255) return false;
        out[i] = (u8)v[i];
    }
    return true;
}

static void SanitizeName(char *name)
{
    for (; *name; ++name)
        if (*name == '\t' || *name == '\r' || *name == '\n') *name = ' ';
}

static void LoadProfiles(void)
{
    profileCount = 0;
    FILE *f = fopen(PROFILE_PATH, "r");
    if (!f) return;

    char line[96];
    while (profileCount < MAX_PROFILES && fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab++ = '\0';
        tab[strcspn(tab, "\r\n")] = '\0';
        char *tab2 = strchr(tab, '\t');
        if (tab2) *tab2++ = '\0';
        u8 parsed[4];
        if (line[0] && ParseIpv4(tab, parsed)) {
            DnsProfile *p = &profiles[profileCount];
            snprintf(p->name, sizeof(p->name), "%.32s", line);
            snprintf(p->dns, sizeof(p->dns), "%.15s", tab);
            p->dns2[0] = '\0';
            // An unparsable secondary is dropped, i.e. the default is used.
            if (tab2 && ParseIpv4(tab2, parsed)) snprintf(p->dns2, sizeof(p->dns2), "%.15s", tab2);
            profileCount++;
        }
    }
    fclose(f);
}

static bool SaveProfiles(void)
{
    mkdir("sd:/wii", 0777);
    mkdir(PROFILE_DIR, 0777);
    FILE *f = fopen(PROFILE_PATH, "w");
    if (!f) return false;
    for (int i = 0; i < profileCount; ++i)
        if (profiles[i].dns2[0])
            fprintf(f, "%s\t%s\t%s\n", profiles[i].name, profiles[i].dns, profiles[i].dns2);
        else
            fprintf(f, "%s\t%s\n", profiles[i].name, profiles[i].dns);
    bool ok = fclose(f) == 0;
    return ok;
}

// Detection logic from larsenv/GlowWii.
static bool IsDolphin(void)
{
    s32 fd = IOS_Open("/dev/dolphin", IPC_OPEN_NONE);
    if (fd < 0) return false;
    IOS_Close(fd);
    return true;
}

// vWii (Wii U): the vWii NandLoader title (0x200) is installed. From priiloader.
static bool IsVWii(void)
{
    u32 count = 0;
    if (ES_GetTitleContentsCount(0x0000000100000200ll, &count) < 0) return false;
    return count > 0;
}

static void PresentFrame(void)
{
    VIDEO_WaitVSync();
}

static void ClearConsole(void)
{
    printf("\x1b[2J");
    printf("\x1b[1;1H");
}

static bool AddProfile(void)
{
    if (profileCount >= MAX_PROFILES) return false;
    char name[33] = {0};
    char dns[16] = {0};
    char dns2[16] = {0};
    u8 parsed[4];

    if (!OnScreenKeyboard("Profile name:", name, sizeof(name))) return false;
    if (!OnScreenKeyboard("Primary DNS (e.g. 1.1.1.1):", dns, sizeof(dns))) return false;
    if (!ParseIpv4(dns, parsed)) {
        ClearConsole();
        printf("Invalid IPv4 address.\n\nPress A to return.\n");
        while (1) {
            if (Controller_Scan(CONTROLLER_BUTTONS_DOWN) & WPAD_BUTTON_A) break;
            PresentFrame();
        }
        return false;
    }

    // Cancelling (HOME) or an empty entry keeps the default secondary DNS.
    if (OnScreenKeyboard("Secondary DNS (cancel = " DEFAULT_SECONDARY_DNS "):", dns2, sizeof(dns2)) &&
        !ParseIpv4(dns2, parsed)) {
        ClearConsole();
        printf("Invalid IPv4 address.\n\nPress A to return.\n");
        while (1) {
            if (Controller_Scan(CONTROLLER_BUTTONS_DOWN) & WPAD_BUTTON_A) break;
            PresentFrame();
        }
        return false;
    }

    SanitizeName(name);
    snprintf(profiles[profileCount].dns2, sizeof(profiles[profileCount].dns2), "%s", dns2);
    snprintf(profiles[profileCount].name, sizeof(profiles[profileCount].name), "%s", name);
    snprintf(profiles[profileCount].dns, sizeof(profiles[profileCount].dns), "%s", dns);
    profileCount++;
    if (!SaveProfiles()) {
        profileCount--;
        return false;
    }
    return true;
}

// Returns the chosen profile index, or -1 to exit without applying.
static int ChooseProfile(int *target)
{
    int selected = 0;
    bool redraw = true;

    while (1) {
        int addIndex = profileCount;
        if (redraw) {
            ClearConsole();
            printf("Wii DNS Switcher\n\nSaved DNS profiles:\n\n");
            for (int i = 0; i < profileCount; ++i) {
                if (profiles[i].dns2[0])
                    printf("%c %s  [%s, %s]\n", i == selected ? '>' : ' ', profiles[i].name, profiles[i].dns,
                           profiles[i].dns2);
                else
                    printf("%c %s  [%s]\n", i == selected ? '>' : ' ', profiles[i].name, profiles[i].dns);
            }
            printf("%c + Add DNS profile\n", selected == addIndex ? '>' : ' ');
            printf("\nTarget: %s\n", TargetName(*target));
            printf("A: select   1: change target\n");
            printf("2: delete profile          HOME: exit\n");
            redraw = false;
        }

        u32 down = Controller_Scan(CONTROLLER_BUTTONS_DOWN);

        if ((down & WPAD_BUTTON_UP) && selected > 0) {
            selected--;
            redraw = true;
        }
        if ((down & WPAD_BUTTON_DOWN) && selected < addIndex) {
            selected++;
            redraw = true;
        }
        if (down & WPAD_BUTTON_A) {
            if (selected < profileCount) return selected;
            if (AddProfile()) selected = profileCount - 1;
            redraw = true;
        }
        if (down & WPAD_BUTTON_1) {
            *target = (*target + 1) % 4;
            SaveTarget(*target);
            redraw = true;
        }
        if ((down & WPAD_BUTTON_2) && selected < profileCount) {
            for (int i = selected; i < profileCount - 1; ++i)
                profiles[i] = profiles[i + 1];
            profileCount--;
            SaveProfiles();
            if (selected > profileCount) selected = profileCount;
            redraw = true;
        }
        if (down & WPAD_BUTTON_HOME) return -1;

        PresentFrame();
    }
}

static s32 ApplyProfile(const DnsProfile *profile, int target, int *changed)
{
    u8 primary[4];
    if (!ParseIpv4(profile->dns, primary)) return ISFS_EINVAL;
    // Secondary is the profile's own, or 1.1.1.1 (matching the 3DS switcher).
    u8 secondary[4];
    if (!ParseIpv4(profile->dns2[0] ? profile->dns2 : DEFAULT_SECONDARY_DNS, secondary)) return ISFS_EINVAL;

    netconfig_t config;
    s32 rc = NetConfigLoad(&config);
    if (rc != ISFS_OK) return rc;

    *changed = 0;
    int first = target == 0 ? 0 : target - 1;
    int last = target == 0 ? WIFI_SLOT_COUNT - 1 : target - 1;
    for (int slot = first; slot <= last; ++slot) {
        if (!NetConfigSlotInUse(&config, slot)) continue;
        NetConfigSetDns(&config, slot, primary, secondary);
        (*changed)++;
    }

    if (*changed == 0) return ISFS_EINVAL;

    /* Back up the untouched config to the SD card first: config.dat.orig is
     * written once and never replaced, config.dat.bak holds the last state
     * before each change. Refuse to write NAND if the backup can't be made. */
    netconfig_t before;
    rc = NetConfigLoad(&before);
    if (rc != ISFS_OK) return rc;
    mkdir("sd:/wii", 0777);
    mkdir(PROFILE_DIR, 0777);
    FILE *orig = fopen(ORIGINAL_PATH, "rb");
    if (orig)
        fclose(orig);
    else if (NetConfigBackup(&before, ORIGINAL_PATH) != 0)
        return ERR_BACKUP_FAILED;
    if (NetConfigBackup(&before, BACKUP_PATH) != 0) return ERR_BACKUP_FAILED;

    rc = NetConfigSave(&config);
    if (rc != ISFS_OK) return rc;
    return NetConfigVerify(&config);
}

static u32 UpdateButtons(void)
{
    return Controller_Scan(CONTROLLER_BUTTONS_DOWN);
}

/* Crash reports go here, only if the user presses A after a crash */
#define CRASH_DSN "https://a2f13f0b658305a930d2cfbc3b05c764@o107347.ingest.us.sentry.io/4512624664510464"

int main(int argc, char **argv)
{
    VIDEO_Init();
    Controller_Init();

    rmode = VIDEO_GetPreferredMode(NULL);
    xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    console_init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight, rmode->fbWidth * VI_DISPLAY_PIX_SZ);

    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (rmode->viTVMode & VI_NON_INTERLACE) VIDEO_WaitVSync();
    OnScreenKeyboard_SetVideo(rmode, xfb);

    /* Dolphin ignores the Wii's DNS settings, and a Wii U's connection
     * settings are managed on the Wii U itself, so refuse to run on either. */
    bool dolphin = IsDolphin();
    if (dolphin || IsVWii()) {
        printf("\x1b[2;0HWii DNS Switcher\n\n");
        if (dolphin) {
            printf("This tool doesn't work on Dolphin Emulator.\n");
            printf("Dolphin ignores the Wii's DNS settings.\n");
        } else {
            printf("This tool doesn't work on a Wii U.\n");
            printf("Manage DNS on the Wii U side instead.\n");
        }
        printf("\nPress HOME to exit.\n");
        while (!(Controller_Scan(CONTROLLER_BUTTONS_DOWN) & WPAD_BUTTON_HOME))
            PresentFrame();
        goto done;
    }

    fatInitDefault();

    /* One update check at boot: B skips it, failures are silent. */
    printf("\x1b[2;0H");
    WIIUPDATE_SetAppPath(argc > 0 ? argv[0] : NULL);
    /* after a crash, ask whether to send the report; nothing is sent unless A is pressed */
    WIIUPDATE_CrashInit("Wii-DNS-Switcher", APP_VERSION, CRASH_DSN, NULL);
    WIIUPDATE_CrashConsole(UpdateButtons);
    if (WIIUPDATE_CheckConsole("quatric", "Wii-DNS-Switcher", APP_VERSION, UpdateButtons) == WIIUPDATE_UPDATED)
        goto done;

    s32 isfsRc = ISFS_Initialize();
    if (isfsRc != ISFS_OK) {
        printf("Could not initialize ISFS: %d\n\n", (int)isfsRc);
        printf("This tool needs NAND access via ISFS; run it from the Homebrew\n");
        printf("Channel or another loader that grants it.\n");
        goto done;
    }

    LoadProfiles();
    int target = LoadTarget();

    while (1) {
        int profileIndex = ChooseProfile(&target);
        if (profileIndex < 0) break;

        int changed = 0;
        s32 rc = ApplyProfile(&profiles[profileIndex], target, &changed);
        ClearConsole();
        if (rc == ISFS_OK) {
            printf("Applied %s to %d connection slot%s.\n", profiles[profileIndex].name, changed,
                   changed == 1 ? "" : "s");
            PresentFrame();
            usleep(700000);
            break;
        }

        printf("DNS write failed: %d\n", (int)rc);
        if (rc == ERR_BACKUP_FAILED)
            printf(
                "\nCould not back up config.dat to the SD card, so nothing was\nchanged. Check the card is inserted and not write-locked.\n");
        else if (rc == ISFS_EINVAL)
            printf("\nNo configured connection slot matched, or the write did not verify.\n");
        printf("\nPress A to return.\n");
        while (1) {
            if (Controller_Scan(CONTROLLER_BUTTONS_DOWN) & WPAD_BUTTON_A) break;
            PresentFrame();
        }
    }

    ISFS_Deinitialize();

done:
    Controller_Shutdown();
    return 0;
}
