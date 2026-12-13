/*
 * host.c - run recompiled Mario Kart Arcade GP DX.
 *
 * There is very little to do here, and that is the point. The runtime maps the
 * executable where it was linked, points every IAT slot at the runtime, and
 * gives the guest a stack; the lifted code is the game. This hands control to
 * the PE entry point and gets out of the way.
 *
 * Everything the game reaches for that is not its own code arrives as
 * hle_call(). Most of it is Windows and gets forwarded to the host's own DLLs.
 * What is left is the cabinet - the JVS I/O the wheel and coins arrive on, the
 * card reader, the camera - and each of those aborts naming itself, so the way
 * to work on this port is to run it and read what it asks for.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "es3_rt.h"

#ifdef _WIN32
/*
 * Who ended the run.
 *
 * The game stopped with exit code 0 after twenty-five seconds, with its main
 * thread blocked in WaitForSingleObject and not one of the traced exit paths
 * touched - no `exit`, no `ExitThread`, no `TerminateProcess`. Something
 * called ExitProcess, and an import handler cannot see it because the guest
 * does not import it: it is reached from inside a forwarded library, or from
 * code this runtime never routed.
 *
 * A TLS callback does see it. Windows runs DLL_PROCESS_DETACH on the thread
 * that called ExitProcess, before the process goes, so this names that thread -
 * and the dispatch trail says what that thread was doing.
 */
static void NTAPI on_detach(void *h, DWORD reason, void *reserved)
{
    (void)h; (void)reserved;
    if (reason != DLL_PROCESS_DETACH) return;
    fprintf(stderr, "\n[host] the process is exiting, on thread %lu\n",
            GetCurrentThreadId());
    es3_report_state("who ended it");
    fflush(stderr);
}

#pragma section(".CRT$XLB", long, read)
__declspec(allocate(".CRT$XLB")) PIMAGE_TLS_CALLBACK es3_tls_cb = on_detach;
#pragma comment(linker, "/INCLUDE:__tls_used")
#endif


/*
 * The cabinet's I/O board, answered where the game asks for it.
 *
 * 0x007A8590 is "how many Namco I/O boards are on the USB bus". It builds the
 * USB host controller interface GUID, enumerates every controller, walks the
 * device tree under each one and counts the devices that match. On a cabinet
 * that is one. On a desktop it is zero, and zero is the answer that stops the
 * game dead:
 *
 *     005C1EEF  call 0x7a8590
 *     005C1EFB  cmp eax, 1
 *     005C1EFE  je   0x5c1f38      ; one board: get on with it
 *     005C1F00  jle  0x5c1f1b
 *     005C1F1F  push 0x51          ; none: mode 0x51
 *     005C1F21  call 0x5c2c50
 *
 * Mode 0x51 is one of the forty-one entries in the table at 0x00871A10 whose
 * first word is 1, and 0x005C38B0 returns true when any of the five slots at
 * [[0x959B64]]+0x3C holds such a mode. The frame loop tests exactly that:
 *
 *     006AB9D2  call 0x5c38b0
 *     006AB9D9  je   0x6aba86      ; true: skip the task tick entirely
 *     006AB9FE  call 0x746b90      ; the task tick, never reached
 *
 * So with no board the game runs its frame, ticks nothing, builds no scene and
 * presents an empty back buffer - about twenty times a second, for ever. The
 * slot array reads 00000051 00000066 00000066 00000066 00000066: slot zero in
 * mode 0x51, the rest empty.
 *
 * Emulating the USB tree underneath this would mean faking SetupAPI, the hub
 * IOCTLs and a device descriptor, to answer a question whose honest answer on
 * a machine standing in for a cabinet is "one". So answer it here. cdecl: the
 * caller does its own `add esp, 4`, so only the return address is consumed.
 *
 * ES3_NO_BOARD leaves the real count in place, which is how to see what the
 * game does with no I/O at all.
 */
static int mk_io_board_count(CPU *c)
{
    static int off = -1, said, said_obj, walked;
    if (off < 0) off = getenv("ES3_NO_BOARD") != NULL;
    if (!said) {
        said = 1;
        fprintf(stderr, off
            ? "[board] letting the game count I/O boards for itself; it still "
              "gets a cabinet ID, which is a separate question "
              "(ES3_NO_BOARD).\n"
            : "[board] the game asked how many I/O boards are on the USB bus; "
              "saying one.\n");
    }
    /*
     * Two answers, and they were never the same answer.
     *
     * This hook grew a second job - the cabinet ID below - and ES3_NO_BOARD
     * switched off both. That only started to matter once the runtime could
     * present a real synthetic board (ES3_IOBOARD): handing the count back to
     * the game also took away its serial number, so the ID check set mode
     * 0x52, the frame loop skipped the task tick, and the startup checklist
     * never drew a row. Counting the board properly looked like the board
     * making things worse.
     *
     * So ES3_NO_BOARD now means only "do not answer the count". A machine
     * standing in for a cabinet has a serial number either way.
     */
    /*
     * Let the real walk happen ONCE, then answer from what it found.
     *
     * The game asks this about once a second, and the real enumeration is
     * not cheap: it opens every USB host controller on the machine and walks
     * every hub, thousands of DeviceIoControls a pass. On a cabinet that is
     * a couple of devices; on a desktop with eleven hubs it is enough that
     * the startup checklist stopped advancing past its header while the
     * drive-unit step, which times out after 600 ticks, never got there.
     *
     * The count does not change, so there is no reason to keep asking. The
     * first pass is the real one - it is what makes the board credible and
     * fills in the cabinet ID - and every pass after it is answered here.
     */
    if (!off) {
        c->eax = 1;
        c->esp += 4;                  /* the return address, as `ret` would */
    } else if (walked) {
        c->eax = 1;
        c->esp += 4;
        return 1;
    } else {
        walked = 1;                   /* this one goes to the real thing */
    }

    /*
     * And the cabinet's identity, which is the very next thing it asks.
     *
     * Answering the board count moves the slot from mode 0x51 to 0x52 - the
     * next mode that suppresses the task tick - because 0x005C1F8D checks the
     * twelve-character cabinet ID immediately afterwards:
     *
     *     005C1F8D  lea  ebx, [edi + 0x498]   ; the ID
     *     005C1FAF  cmp  eax, 0xc             ; twelve characters
     *     005C1FB2  jne  0x5c2206             ; no: mode 0x52
     *     005C1FF3  call wcsspn(ID, "0123456789")
     *     005C1FFC  cmp  eax, 0xc             ; all twelve of them digits
     *     005C1FFF  jne  0x5c2206
     *
     * On a cabinet that is the serial the security keychip holds. Here the
     * field is twelve nuls, which is why the length check fails. It is part of
     * the same object the board check hands its answer to, reachable from the
     * singleton at 0x00959B64, so write it in the same breath - a machine
     * standing in for a cabinet has a serial number like any other.
     *
     * Only when it is empty: a real one from anywhere else wins.
     */
    {
        /* Not twelve arbitrary digits: the game takes the serial apart and
         * checks the pieces (0x005C2041 onwards).
         *
         *   [0..3] _wtoi  == 0xA96 (2710)     the title
         *   [4]                               read, checked later
         *   [5]    _wtoi  <= 3, or 4, or 9    the variant
         *   [6..7] _wtoi  == 2                the revision
         *   [8..11]                           the unit
         *
         * so "2710" "0" "0" "02" "0001". A cabinet's would differ only in the
         * last four. */
        static const wchar_t serial[] = L"271000020001";
        uint32_t via_global = 0, obj = rd32(0x00959B64u);
        if (obj) via_global = rd32(obj);

        /* edi is the object the caller is working on, and it is the one the
         * check reads two dozen instructions later. The singleton should name
         * the same object; say so if it ever does not, because writing the
         * serial into the wrong one looks exactly like writing it into the
         * right one and having it ignored. */
        if (!said_obj) {
            said_obj = 1;
            fprintf(stderr, "[board] object from edi %08X, from the singleton "
                            "%08X%s\n", c->edi, via_global,
                    c->edi == via_global ? "" : "  <- they differ");
        }
        /* Both copies, because the game compares them.
         *
         * +0x498 is the ID as read from the cabinet this run; +0x54 is the one
         * it remembers. 0x005C2284 walks the two and sets mode 0x52 when they
         * differ - a board that has been swapped - and the copy that syncs
         * them (0x005C2214) only runs on the failure path we are trying not to
         * take. Writing one and not the other trades "no ID" for "the ID
         * changed", which is the same black screen. */
        /*
         * And into BOTH objects, because the one being worked on is not
         * always the one being checked.
         *
         * This used the object in edi only, and the warning above has been
         * saying for a long time that edi and the singleton differ. It did
         * not matter while this hook replaced the enumeration outright: the
         * count alone was enough to get past. It matters as soon as the real
         * enumeration runs (ES3_IOBOARD), because then the ID really is read
         * and compared - mode 0x52, raised from 0x005C22BD - and the copy
         * this wrote was in the object nobody looked at. The symptom was the
         * hook reporting a blank ID over and over: it was writing one, then
         * being asked again about a different object that still had none.
         */
        uint32_t objs[2];
        unsigned k;
        objs[0] = c->edi;
        objs[1] = via_global;
        for (k = 0; k < 2; k++) {
            uint32_t o = objs[k];
            if (!o || (k == 1 && o == objs[0])) continue;
            if (rd16(o + 0x498u) != 0) continue;
            memcpy((void *)(uintptr_t)(o + 0x498u), serial, sizeof serial);
            memcpy((void *)(uintptr_t)(o + 0x54u), serial, sizeof serial);
            fprintf(stderr, "[board] object %08X had no cabinet ID; "
                            "giving it %ls.\n", o, serial);
        }
    }
    return off ? 0 : 1;
}

/*
 * "Is the network a problem?" - answered no, once, where it is asked.
 *
 * 0x00679470 is the whole question. It reads
 *
 *     [0x0095A850]+0x94   the All.Net client's last error   (2 = DNS failed)
 *     [0x0095A894]        the All.Net client object itself
 *     [0x0095A894]+0xDA4  that object's "not ready" flag
 *
 * and returns 1 if any of them says trouble - including, first, the object
 * simply being null. Its caller at 0x005BF4D0 then either raises E05-55 or,
 * either way, puts the boot task into state 3, which is the screen that says
 * `<OFFLINE OPERATION>` and `PLEASE WAIT` and never leaves.
 *
 * Every one of those three inputs is decided in the first seconds of the
 * boot, and whether the object exists at all varies from run to run - the
 * same run twice gives the panel once and the operator screen once. Holding
 * the fields down from outside at ten hertz cannot win a race that is settled
 * once, which is why several careful pokes did nothing.
 *
 * So answer the question instead of arguing with its inputs. A cabinet whose
 * network is working answers no, and this one's is: the link finds itself,
 * the resolver answers, and allnet.c is listening on the loopback.
 *
 * ES3_NO_NET_OK returns 0 from here, which lets the original run and is how
 * to get the panel back.
 */
/*
 * Every error the cabinet files, as it files it.
 *
 * 0x005C37E0 is AddError(code): the code arrives on the stack, the object is
 * in edi, and the five slots it appends to are at [edi+0x3C]. The panel turns
 * a code into a string through the table at 0x00932080, so the code is the
 * name - 29 is ERROR DNS TIMEOUT, 28 is ERROR TIP HOST NOTFOUND, 56 is E05-55.
 *
 * A pre-hook rather than a watchpoint: ES3_WATCH_MEM has to resolve a heap
 * chain before it can arm, and the errors that decide the boot are filed in
 * the first second, before there is anything to point it at. Returns 0, so
 * the game's own AddError still runs.
 */
static int mk_trace_error(CPU *c)
{
    fprintf(stderr, "[err] AddError(%u) from %08X, object %08X\n",
            A32(0), rd32(c->esp), c->edi);
    return 0;
}

/* And the wrapper above it, which is where the interesting caller is: every
 * AddError arrives from inside 0x005C2C50, so its own return address is the
 * only one that names the site that decided. */
static int mk_trace_raise(CPU *c)
{
    uint32_t mode = A32(0);
    fprintf(stderr, "[err] raise(%u) from %08X\n", mode, rd32(c->esp));

    /*
     * Mode 0x52 is "the cabinet ID changed", and the two strings it compares
     * are the whole message: +0x498 is what was read from the board this run
     * and +0x54 what the cabinet remembers. 0x005C1FB2 has already checked
     * that +0x498 is twelve characters by the time this is raised, so a 0x52
     * means they differ rather than that one is missing - and which way they
     * differ says who wrote over whom.
     */
    if (mode == 0x52u) {
        static int said;
        uint32_t obj = rd32(0x00959B64u);
        if (obj) obj = rd32(obj);
        if (obj && !said) {
            said = 1;
            fprintf(stderr, "[err]   read this run  [+0x498] %.24ls\n"
                            "[err]   remembered     [+0x054] %.24ls\n",
                    (const wchar_t *)(uintptr_t)(obj + 0x498u),
                    (const wchar_t *)(uintptr_t)(obj + 0x54u));
        }
    }
    return 0;
}

/*
 * NAMCAM, the cabinet's camera - E08-01, and the reason attract mode was not
 * being drawn at all.
 *
 * The boot's camera task waits for the device and gives up on a count:
 *
 *     005BEB93  cmp dword [edi+0x70], 0x258   ; six hundred frames
 *     005BEB9A  jbe 0x5bebb6                  ; not yet; wait
 *     005BEB9C  cmp dword [edi+0x48], 1       ; still initialising
 *     005BEBA8  push 0x46                     ; then E08-01
 *
 * and E08-01 is not just a line on a panel. 0x005C38B0 returns true when any
 * of the five error slots holds a mode whose entry in the twelve-byte table at
 * 0x00871A10 begins with 1, and the frame loop skips the whole task tick when
 * it does. Mode 70 is such an entry - the same as mode 56, and the same as the
 * 0x51 the missing I/O board used to produce. So the camera failing is the
 * game building no scene, for ever.
 *
 * What it waits on is `[[0x00959B4C]+4]`, and 0x0073ECF0 is what sets it: it
 * asks DirectShow for the video capture category, walks the monikers, checks
 * the first one and writes 1 if it is satisfied. It is a probe and nothing
 * else - every interface it opens is released before it returns, and the flag
 * is the only thing that outlives it. So answering it is answering the same
 * question the I/O board count answers: is the cabinet's hardware here.
 *
 * The object arrives in eax, not ecx, and the function takes no arguments.
 *
 * ES3_NO_CAMERA leaves the real enumeration in place.
 */
/*
 * And the honest half of the same answer: the camera check's OFF path.
 *
 * 0x005BEA80 is the camera task's update, and it has three ways out. With
 * [this+0xAE0] non-zero it polls for the device and, six hundred frames later,
 * raises E08-01. With [this+0xAE0] zero it takes 0x005BEAF0 instead - sets the
 * state to 2, sets [this+0x4C], and the checklist line renders the string at
 * 0x0088AC20, which is "OFF". No error, no wait, and no slot holding a mode
 * that suppresses the task tick.
 *
 * That is what [this+0xAE0] is for: it is the cabinet's camera-fitted setting,
 * and a cabinet without one says so. Saying it here is closer to the truth
 * than mk_camera_present's "there is a device" - which is kept because it is
 * what the probe would answer on a machine that did have a webcam, and
 * ES3_CAMERA_ON selects it.
 *
 * The object arrives in ecx (the function's first act is `mov edi, ecx`).
 */
static int mk_camera_off(CPU *c)
{
    static int off = -1, said;
    if (off < 0) off = getenv("ES3_CAMERA_ON") != NULL;
    if (off || !c->ecx) return 0;
    if (rd32(c->ecx + 0x0AE0u) != 0) {
        wr32(c->ecx + 0x0AE0u, 0);
        if (!said) {
            said = 1;
            fprintf(stderr, "[cam] no NAMCAM on this machine; telling the boot "
                            "the camera is not fitted, which is the answer it "
                            "has a checklist line for (ES3_CAMERA_ON to make "
                            "it look for one).\n");
        }
    }
    return 0;                         /* the game's own update still runs */
}

static int mk_camera_present(CPU *c)
{
    static int off = -1, said;
    /*
     * Off unless asked for, because claiming a camera that is not there is
     * worse than having none.
     *
     * The object at [0x00959B4C] is eight bytes built as { interface = NULL,
     * present = 0 } at 0x006AAD7F. The real 0x0073ECF0 builds a capture graph
     * and sets BOTH. This only ever set the present byte, so the game was
     * told a camera existed and handed a null interface to reach it with -
     * and it believed the byte. The first time anything asked, on the frame a
     * game actually starts, it faulted in 0x0069EB20.
     *
     * It also contradicted mk_camera_off(), which tells the boot the camera
     * is not fitted. Two stand-ins for one piece of hardware, disagreeing.
     *
     * Letting the real function run is the honest answer and the working one:
     * it looks for a camera, does not find one, and leaves present = 0, which
     * is a state the game has a checklist line for and handles everywhere.
     * With this off a race starts and ends cleanly; with it on the process
     * died every time credits were satisfied.
     */
    if (off < 0) off = getenv("ES3_CAMERA_PRESENT") == NULL;
    if (off || !c->eax) return 0;
    if (!said) {
        said = 1;
        fprintf(stderr, "[cam] the game looked for the NAMCAM on the video "
                        "capture bus; saying it is there (ES3_NO_CAMERA to let "
                        "it look for itself).\n");
    }
    wr8(c->eax + 4u, 1);              /* the flag the boot task polls */
    c->esp += 4;                      /* the return address, as `ret` would */
    return 1;
}

/*
 * "This is a cabinet boot", which is what decides whether the board is
 * authenticated at all.
 *
 * 0x004636A0 is the boot's All.Net step, and its first test is one byte:
 *
 *     004636D9  cmp byte [[0x00959B1C]+3], 0
 *     004636DC  jne 0x4636f2                   ; a cabinet: authenticate
 *     004636E5  call log("...no board authentication")
 *     004636EA  mov byte [esi], 1              ; and mark it done
 *
 * and the string it logs says exactly what the zero means:
 * "筐体起動ではないので基板認証なし" - not a cabinet boot, so no board
 * authentication. With it zero the whole All.Net exchange is skipped, the boot
 * task never reaches 0x005BF4D0, and the cabinet sits in <OFFLINE OPERATION>
 * on the operator menu for ever. Nothing in this runtime was ever asked about
 * the network, which is why none of the hooks that answer it printed anything.
 *
 * This machine IS standing in for a cabinet, so it says so - once, where the
 * byte is read, rather than as a poke held down ten times a second against a
 * field the game may want to change later.
 *
 * ES3_NOT_A_CABINET leaves it alone, which is how to get the operator menu
 * back.
 */
static int mk_cabinet_boot(CPU *c)
{
    static int off = -1, said;
    uint32_t cfg;

    (void)c;
    if (off < 0) off = getenv("ES3_NOT_A_CABINET") != NULL;
    if (off) return 0;
    cfg = rd32(0x00959B1Cu);
    if (cfg && rd8(cfg + 3u) == 0) {
        wr8(cfg + 3u, 1);
        if (!said) {
            said = 1;
            fprintf(stderr, "[net] the boot was about to skip board "
                            "authentication because this is not a cabinet; "
                            "saying it is (ES3_NOT_A_CABINET).\n");
        }
    }
    return 0;                         /* the game's own step still runs */
}

/*
 * Did attract mode start? Two addresses that say so, and have never fired.
 *
 * 0x006A5140 builds the attract scene - it reads [0x0095A87C], the cabinet
 * link object, at 0x006A5196 and constructs clAttractDemoLoader at 0x006A51D6.
 * 0x005C4A80 is the loader's own entry, and the game logs "AttractType : [%d]"
 * from 0x005C4AAE when it runs.
 *
 * No log this port has ever produced contains the word Attract, so neither of
 * them has been reached. They are bound so that the moment one is, it says so
 * - which is the difference between "attract mode is not drawing" and "attract
 * mode was never asked for", and every hour spent on the first of those while
 * it was really the second is an hour wasted.
 *
 * ES3_NO_ATTRACT_TRACE turns the two lines off.
 */
static int mk_attract_note(CPU *c)
{
    static int off = -1, said_scene, said_load;
    uint32_t from = rd32(c->esp);
    (void)from;
    if (off < 0) off = getenv("ES3_NO_ATTRACT_TRACE") != NULL;
    if (off) return 0;
    if (!said_scene) {
        said_scene = 1;
        fprintf(stderr, "[attract] the attract scene is being built\n");
    }
    (void)said_load;
    return 0;
}

static int mk_attract_load(CPU *c)
{
    static int said;
    if (!said && !getenv("ES3_NO_ATTRACT_TRACE")) {
        said = 1;
        fprintf(stderr, "[attract] clAttractDemoLoader started, type %u - "
                        "this is attract mode\n", c->eax);
    }
    return 0;
}

/*
 * The steering potentiometer, which is not wired to anything here.
 *
 * E23-01, STEERING VOLUME DEVICE ERROR, and like every other cabinet error it
 * is a mode whose entry at 0x00871A10 begins with 1 - so filing it stops the
 * frame loop's task tick and the game draws nothing.
 *
 * 0x005BEF80 is NOT the steering task. It was called that here for a long
 * time and the mistake cost days: every "steering fix" landed on this row,
 * the icon on screen never changed, and the DirectInput work that was
 * genuinely needed could not show because the game had already decided no
 * wheel was fitted and stopped reading one.
 *
 * Its three strings settle it - 0x0088ABEC "ＯＫ", 0x0088AC20 "OFF", and
 * 0x0088AC54 "カード売り切れ中", cards sold out. A row that can report sold
 * out is the IC CARD VENDOR. The steering row is 0x005BEBD0, it renders
 * ステアリングチェック at 0x0088A9B0, its fields are +0x4C and +0xADC, and
 * mk_drive_board_connected answers it.
 *
 * Decode the strings before naming a check. This one has the camera's shape
 * exactly, which is what made the wrong name plausible:
 *
 *     005BEF8F  cmp dword [edi+0x54], 2      ; the check is complete
 *     005BEF94  cmp dword [edi+0xad8], 0     ; and the device is fitted
 *     005BF0E0  cmp dword [edi+0x70], 0x384  ; nine hundred frames
 *     005BF0E9  cmp dword [edi+0x54], 0      ; nothing decided yet
 *     005BF0FB  push 0x61                    ; then E23-01
 *
 * The sub-state it is waiting on is advanced by 0x005BDCC0, which only says
 * yes when the drive board has answered - and the drive board never speaks
 * (see mk_drive_board_connected). So say what is true: the check is complete
 * and the potentiometer is not fitted. That is the same answer mk_camera_off
 * gives, through the same two fields, and it leaves the boot with a checklist
 * line rather than an error that stops everything.
 *
 * ES3_STEERING_ON leaves it to the serial port.
 */
static int mk_steering_off(CPU *c)
{
    static int off = -1, said;
    if (off < 0) off = getenv("ES3_STEERING_ON") != NULL;
    if (off || !c->ecx) return 0;

    /*
     * Every call, not only the first.
     *
     * Writing it once was not enough. This hook returns 0, so the game's own
     * steering task still runs behind it, decides for itself that the
     * potentiometer is absent, and puts [this+0xAD8] back to zero. On screen
     * that is the crossed-out steering wheel in the corner - and far worse,
     * a game that believes no wheel is fitted never reads one.
     *
     * On this cabinet the menus are navigated BY STEERING: there are no
     * direction switches to press, which is why the d-pad and the arrow keys
     * appear to do nothing and only ITEM and COIN work. So a zero here is not
     * "steering is broken", it is every control dead.
     */
    {
        static uint32_t rezeroed;
        if (rd32(c->ecx + 0xAD8u) == 0u && rezeroed < 0xFFFFFFFFu) {
            if (++rezeroed == 2u)          /* the first is simply the initial state */
                fprintf(stderr,
                    "[wheel] the game keeps putting the wheel back to NOT "
                    "FITTED; holding it at fitted every frame.\n");
        }
        wr32(c->ecx + 0xAD8u, getenv("ES3_STEERING_OFF") ? 0u : 1u);
    }

    if (rd32(c->ecx + 0x54u) != 2u) {
        /* Complete, and PRESENT - not "not fitted".
         *
         * [this+0xAD8] zero takes 0x005BEFE0, which renders the string at
         * 0x0088AC20: "OFF". A cabinet that reports its wheel as absent is a
         * cabinet nobody can play, and the boot draws a crossed-out steering
         * wheel in the corner to say so. Above zero takes 0x005BEFA4 instead,
         * which renders 0x0088ABEC - "OK" - as long as [[0x00959B38]+0x1A0] is
         * zero, and it is measured zero here. ES3_STEERING_OFF goes back to
         * OFF for comparison. */
        wr32(c->ecx + 0x54u, 2u);     /* the check is complete */
        wr32(c->ecx + 0xAD8u,
             getenv("ES3_STEERING_OFF") ? 0u : 1u);
        if (!said) {
            said = 1;
            /* Say what is written, not what was written two revisions ago.
             * This claimed "not fitted" long after the code started writing
             * fitted, and a log that contradicts its own code costs more
             * than no log at all - it sent this session looking for a
             * missing wheel that was already being reported present. */
            fprintf(stderr, "[wheel] no steering potentiometer answers on "
                            "this machine; telling the boot the check is "
                            "done and the wheel IS fitted%s "
                            "(ES3_STEERING_OFF for absent, ES3_STEERING_ON "
                            "to leave it to the serial port).\n",
                    getenv("ES3_STEERING_OFF") ? " - overridden to absent" : "");
        }
    }
    return 0;                         /* the game's own task still runs */
}

/*
 * The IC card vendor, which is the check the boot actually stops on.
 *
 * With the checklist printed as text (mk_trace_check) the list ends after the
 * line at y=364 and nothing ever posts the next one, at y=390 - which on
 * screen is IC CARD VENDOR CHECK, the row that sits there animating while the
 * rest of the boot waits.
 *
 * 0x005BF120 owns that row and has the shape every one of these has, with one
 * difference worth writing down: its state is at [this+0x58], not [this+0x54]
 * like the check above it. It posts "OK" (0x0088ABEC) when the state is 2 and
 * [this+0xAD8] is above zero, and "OFF" (0x0088AC20) when it is not; until the
 * state reaches 2 it posts nothing at all, which is the hang.
 *
 * Nothing can move that state here. The vendor is a serial device on COM2 or
 * COM4, and this runtime deliberately stopped answering those ports - jvs.c
 * was replying to the card reader in JVS, which is what E07-11 was. So the
 * honest answer is the same one the camera and the wheel get: the check is
 * complete, and the device is there.
 *
 * ES3_NO_CARD_VENDOR leaves it to the serial port, which is how to watch the
 * boot stop here again.
 */
static int mk_card_vendor_done(CPU *c)
{
    static int off = -1, said;
    if (off < 0) off = getenv("ES3_NO_CARD_VENDOR") != NULL;
    if (off || !c->ecx) return 0;
    if (rd32(c->ecx + 0x58u) != 2u) {
        wr32(c->ecx + 0x58u, 2u);     /* the check is complete */
        wr32(c->ecx + 0xAD8u, 1u);    /* and the vendor is there */
        /* And hand on to the next step, which this shortcut would otherwise
         * strand. 0x005BF120 only writes [+0x5C] on the path it takes when
         * [+0x58] is not yet 2 (at 0x005BF17A and 0x005BF1D4); setting 0x58
         * here means it takes the "already done" branch instead and the
         * vendor R/W step after it never leaves whatever state it started
         * in. That is one whole row of the checklist, and the boot sits on
         * it for ever. */
        wr32(c->ecx + 0x5Cu, 1u);     /* ask the vendor R/W step */
        wr32(c->ecx + 0x70u, 0u);     /* with its timeout counter reset */
        if (!said) {
            said = 1;
            fprintf(stderr, "[card] the IC card vendor is on a serial port "
                            "nothing answers; saying its check is done "
                            "(ES3_NO_CARD_VENDOR).\n");
        }
    }
    return 0;                         /* the game's own task still runs */
}

/*
 * IC CARD VENDOR R/W CHECK, the row the boot actually sits on.
 *
 * 0x005BF220 is that step, and it is a three-state machine on [this+0x5C]:
 * 1 is "ask", 2 is "done", 3 is "in progress" - and 3 draws its row inline
 * instead of calling 0x005BF900, which is why the trace above never showed
 * y=442 and I spent a while believing the row was missing. It is not
 * missing. It says PROGRESS for ever.
 *
 * The ask, at 0x005BF2D3, is 0x00678D30: "is the vendor link up?" It is true
 * only when [0x00952827] and [0x0095A87C] are both set, and 0x0095A87C is the
 * AMNet session handle, which nothing here ever hands out. So the step falls
 * through to 0x006789E0, which opens a socket to a vendor that does not
 * exist, returns 0, and latches state 3.
 *
 * 0x00678D30 has exactly one caller - this check - so answering it is the
 * whole fix, and it costs the network phase nothing: state 1 then takes the
 * 0x005BF320 path, which is the same "done" the real cabinet reaches.
 */
/*
 * What the card's sixteen bytes look like by the time the cipher sees them.
 *
 * 0x007AE4A0 takes the out struct and the card's field, matches "NBGIC" plus a
 * generation digit against the table at 0x0081DCB0, then Blowfish-decrypts an
 * eight byte block out of that field and folds a check byte over the result.
 * Which eight of the sixteen, and where the check byte sits, is read in the
 * listing through a stack copy whose base moves across several pushes - and
 * hand-tracking that is exactly how the crypto got called RSA earlier today.
 *
 * So ask the game instead. This prints the field verbatim, and card.c can put
 * a distinctive pattern on the card, which makes the mapping from card bytes
 * to field bytes something to read off rather than derive.
 *
 * Returns 0 always: the game's own code runs, this only watches.
 * ES3_TRACE_CARDFIELD to switch on.
 */
static int mk_card_field(CPU *c)
{
    static int on = -1, said;
    uint32_t field;
    int i;

    if (on < 0) on = getenv("ES3_TRACE_CARDFIELD") != NULL;
    if (!on || said > 7) return 0;
    said++;

    /* At entry the arguments are still where the caller pushed them. */
    field = A32(1);
    fprintf(stderr, "[cardfield] 0x007AE4A0(out=%08X, field=%08X):",
            A32(0), field);
    if (field) {
        fputc(' ', stderr);
        for (i = 0; i < 16; i++) fprintf(stderr, "%02X ", rd8(field + i));
        fputc('|', stderr);
        for (i = 0; i < 16; i++) {
            unsigned char b = rd8(field + i);
            fputc(b >= 0x20 && b < 0x7F ? (char)b : '.', stderr);
        }
        fputc('|', stderr);
    }
    fputc('\n', stderr);
    fflush(stderr);
    return 0;
}

/*
 * Which of the card functions actually runs, and with what.
 *
 * There are three validators - 0x007ACE40, 0x007AD0E0 and 0x007AD1D0 - each
 * accepting a different set of generation digits, and reading the listing did
 * not say which one a tapped card goes through. Hooking 0x007AE4A0 to find out
 * printed nothing at all, because the rejection happens before the cipher is
 * ever reached. So log the whole family and let the game answer.
 *
 * Each prints its first two arguments and the return address that reached it,
 * once per call site, and lets the original run. ES3_TRACE_CARDFN.
 */
static void card_fn(CPU *c, const char *what)
{
    static int on = -1;
    static struct { const char *what; uint32_t from; } seen[24];
    static int n;
    uint32_t from;
    int i;

    if (on < 0) on = getenv("ES3_TRACE_CARDFN") != NULL;
    if (!on) return;
    from = rd32(c->esp);
    for (i = 0; i < n; i++)
        if (seen[i].what == what && seen[i].from == from) return;
    if (n < 24) { seen[n].what = what; seen[n].from = from; n++; }
    fprintf(stderr, "[cardfn] %s(%08X, %08X) from %08X\n",
            what, A32(0), A32(1), from);
    fflush(stderr);
}

#define MK_CARD_FN(name, label)                     \
    static int name(CPU *c) { card_fn(c, label); return 0; }

MK_CARD_FN(mk_cf_acd40, "007ACD40")
MK_CARD_FN(mk_cf_acdc0, "007ACDC0 second gate")
MK_CARD_FN(mk_cf_ace40, "007ACE40 validator A (0367)")
MK_CARD_FN(mk_cf_ad0e0, "007AD0E0 validator B (2567)")
MK_CARD_FN(mk_cf_ad1d0, "007AD1D0 validator C (1467)")
MK_CARD_FN(mk_cf_ae4a0, "007AE4A0 table lookup")
/* The cipher's own inputs: which bytes of the card become L and R, and which
 * generation context is used. edx carries the context pointer as a register
 * argument, so the generation is (edx - 0x009462A8) / 0x1048. */
static int mk_cf_ae1e0(CPU *c)
{
    static int on = -1, said;
    uint32_t a, b, base;

    if (on < 0) on = getenv("ES3_TRACE_CARDFN") != NULL;
    if (!on || said > 3) return 0;
    said++;
    a = A32(0);
    b = A32(1);
    base = GVA(0x009462A8u);
    fprintf(stderr, "[cardfn] blowfish(arg1=%08X -> %08X, arg2=%08X -> %08X)"
                    " context %08X = generation %d\n",
            a, a ? rd32(a) : 0, b, b ? rd32(b) : 0, c->edx,
            c->edx >= base ? (int)((c->edx - base) / 0x1048u) : -1);
    fflush(stderr);
    return 0;
}

/*
 * The six bytes the game actually pulled off the card.
 *
 * 0x007ACE40 does not compare a run of card bytes. It copies four from one
 * local and two from another eight bytes further on, and only then compares
 * five of them against "NBGIC" - so the signature is split on the card, which
 * is why writing it contiguously failed. Where the two pieces sit is a stack
 * offset inside a 0x48 byte frame, and this file has already paid twice for
 * deriving those by hand.
 *
 * So watch the comparison instead. memcmp at 0x007CB6AE is called with the
 * literal at 0x0081DC64 as its first argument only on this path, so filtering
 * on that gives the extracted bytes and nothing else. Put a walking pattern on
 * the card and the offsets read straight off the output.
 *
 * ES3_TRACE_CARDCMP.
 */
static int mk_card_memcmp(CPU *c)
{
    static int on = -1, said;
    uint32_t a, b;
    int i;

    if (on < 0) on = getenv("ES3_TRACE_CARDCMP") != NULL;
    if (!on) return 0;
    a = A32(0);
    b = A32(1);
    if (a != 0x0081DC64u || said > 5) return 0;
    said++;

    fprintf(stderr, "[cardcmp] the game extracted:");
    for (i = 0; i < 6; i++) fprintf(stderr, " %02X", rd8(b + i));
    fprintf(stderr, "  |");
    for (i = 0; i < 6; i++) {
        unsigned char v = rd8(b + i);
        fputc(v >= 0x20 && v < 0x7F ? (char)v : '.', stderr);
    }
    fprintf(stderr, "|  (wanted NBGIC + 0/3/6/7)\n");
    fflush(stderr);
    return 0;
}

/*
 * Is the axis enumeration callback actually running?
 *
 * Planting 0x0073FF80 makes it reachable; it does not prove DINPUT8 calls it,
 * and "no input" is the same symptom either way. This logs each call and the
 * object it is being told about, so "never called" and "called and found
 * nothing useful" stop looking alike.
 *
 * The argument is a DIDEVICEOBJECTINSTANCE*: dwSize at +0, the GUID of the
 * object type at +4, dwOfs at +0x14, dwType at +0x18 - the low byte of which
 * says which axis, and bit 0x01000000 marks it an absolute axis.
 */
static int mk_axis_enum(CPU *c)
{
    static int n;
    uint32_t obj = A32(0);
    if (n < 16) {
        n++;
        fprintf(stderr, "[in] axis callback #%d: object %08X", n, obj);
        if (obj)
            fprintf(stderr, " dwOfs %u dwType %08X",
                    rd32(obj + 0x14u), rd32(obj + 0x18u));
        fputc('\n', stderr);
        fflush(stderr);
    }
    return 0;                          /* the game's own callback still runs */
}

/*
 * The steering mode, which is why the kart drove itself into the wall.
 *
 * The pad's axis was never the problem: measured on the wire it gives 0 at
 * full left, 32767 centred and 65535 at full right, and after the range fix
 * the game's own wheel value at rec+0x62C follows it exactly. The game then
 * throws that value away, and 0x0063D0A7 says why:
 *
 *     0063D0A7  cmp dword ptr [eax + 0x77c], 2   ; the steering mode
 *     0063D0AE  je  0x63d0cb                     ; 2: use the analog wheel
 *     0063D0B0  fld dword ptr [0x86aa8c]         ; anything else: 0.3
 *
 * 0.3 of full lock, constantly, in one direction - which is exactly what a
 * kart that steers into the wall on its own looks like.
 *
 * The mode comes from 0x0073FF90, which walks a three entry table at
 * 0x008DA25C comparing the device's product name and returning the mode
 * beside it, or 3 when nothing matches:
 *
 *     [0] mode 0   "Controller (XBOX 360 For Windows)"
 *     [1] mode 1   "JC-PS101U"
 *     [2] mode 2   "Thrustmaster T500 RS Racing wheel"
 *
 * So only a T500 gets the analog path, and the name this runtime writes -
 * "Immersion TouchSense Steering Wheel (USB HID)" - is in none of them, so
 * the lookup falls through to 3. That name is not wrong: a different check
 * at 0x007403FE wants exactly it, and matching there is what designates this
 * device as the wheel at all (mgr+0 and mgr+0x10). One device cannot carry
 * both names, so the name stays as it is and the mode is answered here.
 *
 * Returning 2 rather than forcing rec+0x77C because this is where the answer
 * is decided; writing the field afterwards would leave the decision and its
 * result disagreeing. No stack arguments - the name arrives in edi.
 *
 * ES3_NO_WHEEL_MODE to leave the game's own answer alone.
 */
static int mk_wheel_mode(CPU *c)
{
    static int off = -1, said;
    unsigned mode;
    const char *want;

    if (off < 0) off = getenv("ES3_NO_WHEEL_MODE") != NULL;
    if (off) return 0;

    want = getenv("ES3_WHEEL_MODE");
    mode = want ? (unsigned)strtoul(want, NULL, 0) : 2u;

    if (!said) {
        said = 1;
        fprintf(stderr, "[in] the steering mode lookup wanted a Thrustmaster "
                        "T500; answering %u instead, so it does not fall "
                        "through to 3 and steer with a fixed 0.3 "
                        "(ES3_WHEEL_MODE to change, ES3_NO_WHEEL_MODE to "
                        "stop)\n", mode);
        fflush(stderr);
    }
    /*
     * Which mode, settable, because the table names tell two stories and
     * only the game can say which is right for a pad:
     *
     *   0  "Controller (XBOX 360 For Windows)"   a pad, handled as a pad
     *   1  "JC-PS101U"                           another pad
     *   2  "Thrustmaster T500 RS Racing wheel"   a real wheel, read directly
     *   3  no match                              what we had: a fixed 0.3
     *
     * 2 removed the constant pull, which proves the mode reaches the
     * steering, but left the stick doing nothing - consistent with 2 reading
     * a cabinet wheel this machine does not have. 0 is the mode written for
     * the very pad in your hands, so it is the next one to try.
     */
    c->eax = (uint32_t)mode;
    c->esp += 4;                       /* consume the return address */
    return 1;
}

/* Is this guest address safe to read? A tracer that crashes the game is
 * worse than no tracer, and a register read mid-function is only sometimes
 * a pointer. */
static int mk_readable(uint32_t va, uint32_t len)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!va) return 0;
    if (!VirtualQuery((void *)(uintptr_t)va, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    return (uintptr_t)va + len <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}

/*
 * The steering consumer, watched where it decides.
 *
 * Setting the mode at 0x0073FF90 only helps if the code that READS it is
 * looking at the same record, and 0x0063D000 reaches its one through a
 * chain that has never been checked:
 *
 *     0063D071  mov eax, [ebx + 0x0c]     ; the manager
 *     0063D074  cmp dword ptr [eax + 8], 0  ; how many devices
 *     0063D07A  mov ecx, [eax]            ; the record designated the wheel
 *     0063D07C  cmp dword ptr [ecx + 0x590], 0   ; its state
 *     0063D087  fld dword ptr [ecx + 0x62c]      ; the wheel value
 *     0063D0A7  cmp dword ptr [eax + 0x77c], 2   ; the mode
 *
 * Note the last one reads +0x77C off EAX, the manager's first record, not
 * off the record it just took the wheel from. If those differ, a mode
 * written to one is read from the other and the fix lands nowhere.
 *
 * Printed once, with every link, so the answer is read rather than deduced.
 * ES3_TRACE_STEER.
 */
/*
 * The two things this game has learned to turn on and off, as live flags
 * rather than getenv() calls.
 *
 * They appear as checkboxes under Debug in the host window and can be
 * flipped mid-race, which is the point: both of them were discovered by
 * flipping them and watching what changed, and doing that used to need a
 * rebuild and a fresh boot. The environment variables still set the initial
 * value, so every script and note that used them still works.
 */
int g_mk_pedals    = 1;   /* the triggers drive the accelerator and brake */
int g_mk_pad_wheel = 1;   /* steer from the pad, not the cabinet's counter */

/* What [[0x00959B38]+0x20] held before the steering read cleared it. */
static uint8_t g_wheel_src_was;

/*
 * Give the throttle its unscaled path back.
 *
 * The steering and the throttle read the same byte, and they want opposite
 * answers from it. 0x0063D0D6 uses it to choose between the pad's wheel and
 * the cabinet counter, and clearing it is what made the steering work. Then
 * 0x0063CF12 - in the caller, after 0x0063D110 has returned the throttle -
 * reads it again:
 *
 *     0063CF12  cmp byte [edi+0x20], 0
 *     0063CF16  jne 0x63cf21      ; non-zero: use the pedal as it is
 *     L_0063CF28                  ; zero:     multiply it down and clamp
 *
 * So leaving it clear steers correctly and throttles at a fraction. Measured
 * as a kart that could not keep up with the AI on Rookie in two races, while
 * the same two races on the game's own auto-accel had been winnable.
 *
 * This hook is on the throttle consumer, which the caller invokes at
 * 0x0063CEFA - before the test at 0x0063CF12 - so putting the byte back here
 * lands between the two readers, and each gets the answer it wants.
 */
static int mk_throttle_unscaled(CPU *c)
{
    /* NOT BOUND. Restoring the byte here stopped the pedals dead - auto-accel
     * came back on, which is the game saying the accelerator never arrived.
     *
     * So the byte is not a throttle SCALE, it is a SOURCE selector, and it
     * selects for both readers at once: non-zero means take the wheel and the
     * pedals from the cabinet, which on a desk is a counter nothing drives.
     * Clearing it is what makes both work, and the 0x0063CF28 path it selects
     * is the pad path rather than a penalty. Kept as a note so the next
     * attempt does not repeat it. */
    (void)c;
    return 0;
}


static int mk_steer_consumer(CPU *c)
{
    static int on = -1, said;
    uint32_t mgr, count, rec, state, mode, wheel;

    /*
     * Steer from the wheel this runtime has, not from the board it has not.
     *
     * 0x0063D000 reads the DirectInput wheel into its result and then, at
     * 0x0063D0D6, throws it away again if a byte is set:
     *
     *     0063D0D6  cmp byte [[0x00959B38]+0x20], 0
     *     0063D0DA  je  0x63d0fa          ; clear -> keep the wheel value
     *     0063D0DC  mov eax, [ebx+0x10]   ; set   -> recompute from the
     *     0063D0DF  fild [eax+0x70]       ;          cabinet's own counter
     *     0063D0F7  fstp [ebp-4]          ;          and overwrite it
     *
     * That byte is clear in the menus and SET once a race starts, which is
     * why the wheel steers nothing in game while reading a perfect -1..+1,
     * and why measuring it in attract mode said everything was fine. The
     * counter it switches to is [[0x00959B54]+0x10]+0x70, which on a desk
     * never moves - measured at 57346 in the menu and 57346 mid-race.
     *
     * A pre-hook runs before the compare, so clearing it here keeps the
     * whole function on the path that is already correct.
     *
     * ES3_WHEEL_FROM_BOARD leaves the game to the counter, which is what a
     * real cabinet with a drive board wants.
     */
    if (g_mk_pad_wheel) {
        uint32_t sy = rd32(0x00959B38u);
        if (sy && rd8(sy + 0x20u) != 0) {
            static int said;
            /* Remember it: the THROTTLE reads the same byte a few
             * instructions later, at 0x0063CF12, and takes a scaled-down
             * path when it is clear. mk_throttle_unscaled() puts it back
             * before that test. Clearing it and leaving it clear is what
             * made the kart feel slow while the steering was correct. */
            g_wheel_src_was = rd8(sy + 0x20u);
            wr8(sy + 0x20u, 0);
            if (!said) {
                said = 1;
                fprintf(stderr, "[steer] the game switched to the cabinet's "
                                "own wheel counter, which never moves here; "
                                "keeping it on the pad "
                                "(ES3_WHEEL_FROM_BOARD to allow it).\n");
                fflush(stderr);
            }
        }
    }

    /*
     * The two floats the kart's input struct is actually filled from.
     *
     * 0x0063C8E0 - the same function that applies the steering - copies
     * [[0x00959B54]+0x10]+0xAC and +0xB0 into [this+4]+0 and +4 every frame:
     *
     *     0063C904  mov eax, [edi+0x10]        ; edi = [0x00959B54]
     *     0063C907  fld dword [eax+0xb0]
     *     0063C918  fstp dword [ecx]           ; -> the kart's input struct
     *     0063C91D  fld dword [eax+0xac]
     *     0063C929  fstp dword [edx+4]
     *
     * So these two are what the throttle and brake are, whatever fills them.
     * Printed on change: if they move with the triggers then the pedals are
     * arriving and something further on ignores them, and if they stay at
     * zero the producer is what to find. The DirectInput record's +0x630 has
     * no consumer at all outside the input module, which is why this is the
     * more promising pair.
     */
    {
        static uint32_t la = 0xFFFFFFFFu, lb = 0xFFFFFFFFu;
        uint32_t sg = rd32(0x00959B54u);
        uint32_t io = sg ? rd32(sg + 0x10u) : 0u;
        if (io) {
            uint32_t a = rd32(io + 0xACu), b = rd32(io + 0xB0u);
            if (a != la || b != lb) {
                float fa, fb; memcpy(&fa, &a, 4); memcpy(&fb, &b, 4);
                la = a; lb = b;
                fprintf(stderr, "[in] kart pedals: +0xAC=%.4f +0xB0=%.4f\n",
                        fa, fb);
                fflush(stderr);
            }
        }
    }

    /*
     * The accelerator and the brake, which are BITS and not axes.
     *
     * Days went into feeding the pedals as DirectInput axes because the wheel
     * is one. They are not. Their consumers sit either side of the steering's
     * and test one bit each of the action word:
     *
     *     0063D13A  mov ecx, [[0x00959B54]+4 + 0x44]   ; the action word
     *     0063D13D  and ecx, 0x20                      ; the accelerator
     *     0063D146  fld1                               ; set -> 1.0, else 0.0
     *
     *     0063D1FD  and ecx, 0x40                      ; the brake
     *
     * That word has read 00000000 in every trace taken this session, which is
     * why no pedal value of any scale ever did anything: there was no analog
     * path to get right. It is also what gates the steering's delivery at
     * 0063CEDF, so it is the one field the whole control scheme runs through.
     *
     * Set here rather than anywhere else because this hook is on 0x0063D000,
     * called from 0x0063CECC - and the accelerator's consumer is called from
     * 0x0063CEFA, in the same function, thirteen instructions later. So a
     * write here is in time for the frame it belongs to.
     *
     * A trigger past a third of its travel counts as pressed: a cabinet's
     * pedal is a switch as far as this word is concerned, and the analog
     * refinement, if the game wants one, is somewhere else.
     *
     * ES3_NO_PEDALS leaves the word alone.
     */
    if (g_mk_pedals) {
        uint32_t sing = rd32(0x00959B54u);
        uint32_t mgr  = sing ? rd32(sing + 4u) : 0u;
        if (mgr) {
            uint32_t act = rd32(mgr + 0x44u);
            uint32_t was = act;
            if (g_pedal_gas   > 0.33f) act |=  0x20u; else act &= ~0x20u;
            if (g_pedal_brake > 0.33f) act |=  0x40u; else act &= ~0x40u;
            if (act != was) {
                static int said;
                wr32(mgr + 0x44u, act);
                if (!said) {
                    said = 1;
                    fprintf(stderr, "[in] the pedals are bits 0x20 and 0x40 "
                                    "of the action word, not axes; driving "
                                    "them from the triggers "
                                    "(ES3_NO_PEDALS to stop).\n");
                    fflush(stderr);
                }
            }
        }
    }

    /* The multiplier the throttle is scaled by.
     *
     * 0063C8F0 loads [[0x00959B0C]+4] into [ebp-0xc] and 0063CF34 multiplies
     * the pedal by it. A kart at full trigger that barely moves is either a
     * pedal that is not arriving - ruled out, the bit is set - or this being
     * small. It is a float in a global, so it can simply be read. */
    {
        static int shown;
        uint32_t t = rd32(0x00959B0Cu);
        if (!shown && t && getenv("ES3_TRACE_STEER")) {
            uint32_t w = rd32(t + 4u);
            float f; memcpy(&f, &w, 4);
            shown = 1;
            fprintf(stderr, "[in] throttle multiplier [[0x959B0C]+4] = %.6f\n", f);
            fflush(stderr);
        }
    }

    if (on < 0) on = getenv("ES3_TRACE_STEER") == NULL;
    if (on) return 0;

    /*
     * The one measurement that says whether this consumer is the problem.
     *
     * The poll fills record+0x62C and this function reads it, and both have
     * been watched - separately. Watching the value HERE, every time it
     * changes, is what tells the two apart: if it sweeps, the wheel reaches
     * the consumer and whatever ignores it is further on; if it stays at zero
     * while the poll's trace sweeps, they are not the same record.
     *
     * Printed on change rather than once, because the question is about
     * movement. Reported through the same manager the game itself uses,
     * [0x00959B54]+0x0C, and its designated record.
     */
    {
        static uint32_t last = 0xFFFFFFFFu;
        uint32_t sing = mk_readable(0x00959B54u, 4) ? rd32(0x00959B54u) : 0u;
        uint32_t smgr = (sing && mk_readable(sing + 0x0Cu, 4))
                        ? rd32(sing + 0x0Cu) : 0u;
        if (smgr && mk_readable(smgr, 4)) {
            uint32_t wrec = rd32(smgr);
            if (mk_readable(wrec + 0x62Cu, 4)) {
                uint32_t w = rd32(wrec + 0x62Cu);
                if (w != last) {
                    float f; memcpy(&f, &w, 4);
                    last = w;
                    /* And which of the two sources it will actually use.
                     *
                     * 0x0063D0D6 tests byte [[0x00959B38]+0x20]. Zero keeps
                     * the DirectInput wheel this prints; non-zero throws it
                     * away and recomputes from a raw integer pair at
                     * [[0x00959B54]+0x10]+0x70 and +0x40 - the cabinet's own
                     * wheel, off the board. A perfect -1..+1 here steers
                     * nothing at all when that byte is set, which is exactly
                     * the symptom. */
                    {
                        uint32_t sy = rd32(0x00959B38u);
                        uint32_t sg = rd32(0x00959B54u);
                        uint32_t rec = sg ? rd32(sg + 0x10u) : 0u;
                        /* And the gate at the very top of this function:
                         *
                         *   0063D006  cmp dword [eax+4], 0   ; eax = this
                         *   0063D00A  fldz                   ; result = 0.0
                         *   0063D016  je 0x63d0cd            ; and stays 0.0
                         *
                         * A zero there means the wheel is never read at all
                         * and the caller is handed 0.0, however good the
                         * value in the record is. That is indistinguishable
                         * from "steering does not work" and is the last
                         * thing between this value and the kart. */
                        {
                            /* The last gate between this value and the kart.
                             * The caller at 0063CEDA tests [[this+4]+0x44]
                             * and skips the delivery call when it is zero,
                             * so a perfect value here still steers nothing.
                             * Both are printed because the pair is the
                             * answer: a good value and a zero gate is a
                             * different bug from a zero value. */
                            uint32_t t4 = c->eax ? rd32(c->eax + 4u) : 0u;
                            fprintf(stderr,
                                "[steer] consumer sees %.4f | this+4=%08X "
                                "deliver-gate=%08X source=%u raw=%d\n",
                                f, t4, t4 ? rd32(t4 + 0x44u) : 0u,
                                sy ? rd8(sy + 0x20u) : 0,
                                rec ? (int)rd32(rec + 0x70u) : 0);
                        }
                    }
                    fflush(stderr);
                }
            }
        }
    }

    if (said) return 0;

    /*
     * The manager from the global, not from a register.
     *
     * 0x0063D000 takes its manager from ebx, which the caller sets partway
     * through; at this function's entry ebx is whatever was last in it.
     * Reading through it segfaulted the game once, and after the read was
     * guarded it reported a manager of 004C0045 - wide character text - with
     * 410880264 devices. A guard proves memory is committed, not that it
     * means anything.
     *
     * The singleton at 0x00959B54 holds the same manager at +4 and is true
     * whenever it is non-null, which is what a tracer needs.
     */
    {
        /*
         * +0x0C, which is what the game itself uses. 0x0063C649 does exactly
         * this chain:
         *
         *     0063C649  mov esi, [0x959b54]      ; the singleton
         *     0063C64F  mov ecx, [esi + 0x0c]    ; the manager
         *     0063C652  cmp [ecx + 8], edx       ; its device count
         *     0063C657  mov ecx, [ecx]           ; the wheel record
         *
         * So ebx in 0x0063D000 is the singleton, not the manager, and the
         * +4 first tried here was borrowed from a different chain in the
         * input tracer. Two wrong bases in a row is why this printed a
         * manager made of wide character text.
         */
        uint32_t sing;
        if (!mk_readable(0x00959B54u, 4)) return 0;
        sing = rd32(0x00959B54u);
        if (!mk_readable(sing + 0x0Cu, 4)) return 0;
        mgr = rd32(sing + 0x0Cu);
    }
    if (!mk_readable(mgr, 0x780u)) return 0;
    said = 1;

    count = rd32(mgr + 8u);
    rec   = rd32(mgr);
    mode  = rd32(mgr + 0x77Cu);

    /*
     * Committed is not the same as meaningful. The first version checked
     * only that the memory could be read and duly reported a manager of
     * 004C0045 - wide character text - with 410880264 devices. ebx is not
     * the manager at this function's entry, so the numbers have to be
     * plausible before they are worth printing.
     */
    if (count == 0u || count > 4u) { said = 0; return 0; }
    if (!mk_readable(rec, 0x780u)) { said = 0; return 0; }
    state = mk_readable(rec, 0x780u) ? rd32(rec + 0x590u) : 0u;
    wheel = mk_readable(rec, 0x780u) ? rd32(rec + 0x62Cu) : 0u;

    {
        float f;
        memcpy(&f, &wheel, 4);
        fprintf(stderr,
            "[steer] manager %08X: %u device(s), wheel record %08X, "
            "state %u\n"
            "[steer]   mode at manager+0x77C = %u %s\n"
            "[steer]   wheel value = %.4f\n",
            mgr, count, rec, state, mode,
            mode == 2u ? "(2: the analog path)"
                       : "(not 2: the fixed 0.3 path)", f);
        if (mk_readable(rec, 0x780u))
            fprintf(stderr, "[steer]   mode at record+0x77C = %u\n",
                    rd32(rec + 0x77Cu));
        fflush(stderr);
    }
    return 0;
}

void es3_synthpad_attach(void);

static int mk_vendor_link_up(CPU *c)
{
    static int off = -1;
    if (off < 0) off = getenv("ES3_NO_CARD_VENDOR") != NULL;
    if (off) return 0;
    c->eax = 1u;                      /* the vendor link is up */
    c->esp += 4;                      /* consume the return address */
    return 1;
}

/*
 * UPDATE CHECK, the last row, and the last thing between here and the game.
 *
 * 0x005BF730 is a state machine on [this+0x68] like the vendor step, and its
 * state 2 is "an update is downloading" - drawn inline at y=0x256, left for
 * the updater thread to finish, and on a board with no update server that
 * thread never does. It enters state 2 from state 1 at 0x005BF7DF, on
 * [[0x00959B38]+0x190]: an update is pending.
 *
 * Nothing here can serve one, so the answer is no. With the byte clear the
 * step takes 0x005BF80D instead, asks 0x00679470 - which this file already
 * answers - and writes state 3, complete.
 *
 * The byte is clear when the vendor step reads it at 0x005BF2E1 and set by
 * the time this one does, so it is the network phase that sets it, which is
 * the phase this port only reached once the vendor row stopped stalling.
 *
 * ES3_UPDATE_WAIT leaves it alone, which is how to watch the boot sit on
 * PROGRESS here again.
 */
static int mk_no_update(CPU *c)
{
    static int off = -1, said;
    uint32_t sys;

    (void)c;
    if (off < 0) off = getenv("ES3_UPDATE_WAIT") != NULL;
    if (off) return 0;
    sys = rd32(0x00959B38u);
    if (sys && rd8(sys + 0x190u)) wr8(sys + 0x190u, 0);

    /*
     * And the download itself, which is the route this boot actually takes.
     *
     * With no update pending the step goes to 0x005BF80D, asks 0x00679470 -
     * which says the network is fine, because this file made it fine - and
     * arrives at 0x005BF84F, the real update logic. There it reads one slot
     * of the download table, [[[0x00959B60]+8]+0x48], and:
     *
     *     005BF85A  cmp dword ptr [edx + 0xc], 6
     *     005BF85E  je  0x5bf8b6            ; finished: the check completes
     *     005BF865  call 0x663980           ; else: has it timed out?
     *     005BF887  mov dword ptr [esi + 0x68], 2   ; no: start downloading
     *
     * State 2 draws PROGRESS inline and waits for a download from a server
     * that is a hundred lines of C in allnet.c. 6 is the game's own value for
     * a slot that has finished, so say the slot has finished - which is true:
     * there is no update to fetch and nothing is going to arrive.
     *
     * Only while this step is still asking ([this+0x68] == 1), so the field is
     * not held down over whatever the downloader does with it afterwards.
     */
    if (c->ecx && rd32(c->ecx + 0x68u) == 1u) {
        uint32_t tbl = rd32(0x00959B60u);
        uint32_t slot = tbl ? rd32(rd32(tbl + 8u) + 0x48u) : 0;
        if (slot && rd32(slot + 0xCu) != 6u) {
            wr32(slot + 0xCu, 6u);
            if (!said) {
                said = 1;
                fprintf(stderr, "[upd] the boot is about to download an "
                                "update from a server that is not there; "
                                "saying the download is finished, which it "
                                "is (ES3_UPDATE_WAIT).\n");
            }
        }
    }
    return 0;                         /* the game's own step still runs */
}

/*
 * Free play lives in a file, not in this process.
 *
 * The cabinet's operator settings are sv/TestMode/testmode_<unixtime>.bin in
 * the game tree, 168 bytes, and the layout is readable because 0x00667B50
 * names every field as it walks them: +0xE8 language, +0xEC card_charge,
 * +0xF0 game_charge, +0xF4 continue_charge, +0xF8 freeplay_setup, +0xFC
 * icrw_setup, +0x100 icvender_setup, +0x104 steer_setup, the two namcam
 * settings, three analog calibrations, two volumes, then +0x128..+0x144
 * monday..everyday, and on to +0x174 coin_num and +0x178
 * service_switch_num.
 *
 * In the file those are little-endian dwords starting at offset 2, in that
 * same order, so freeplay_setup is entry 7 at offset 0x1E. The alignment is
 * not a guess: entry 19..26 are eight copies of 1440 - minutes in a day, the
 * weekly closing times - and entry 30 and 31 are C0A80000 and FFFFFF00, an
 * address and a netmask.
 *
 * Bytes 0..1 are CRC-16/ARC over bytes[2:-2] and the last two bytes are its
 * one's complement, which is why editing the file needs the checksum redone:
 * D625 and 29DA sum to FFFF on the original.
 *
 * Nothing here does that. An earlier version of this file resolved the
 * settings through the singleton at [0x00959B60] and wrote freeplay_setup
 * once a frame, and it was writing to four objects that hold nothing - every
 * field of all four reads zero at any point in a boot, so they are not what
 * the game consults. The settings the game uses come from that file, and the
 * honest way to change an operator setting is to change the operator's
 * setting.
 */

/*
 * A coin, when you press one in.
 *
 * The first version of this pinned the credit count at whatever the game was
 * asking for, every frame. It worked - CREDIT(S) went 00/02 to 02/02 - and it
 * is not a coin slot: the count never goes down, so the game can never spend
 * a credit, and an attract loop with credits permanently available is a
 * cabinet that is always mid-transaction. Runs with it pinned crashed; runs
 * with ES3_NO_CREDITS exited cleanly.
 *
 * So take the coin edge the runtime already has - keyboard 5, or either
 * stick click on a pad - and add one credit per press, the way a coin
 * mechanism does. The counters are the ones the task that calls itself
 * "CreditChk." compares:
 *
 *     006A546C  mov edx, [ecx + 0x1c]   ; ecx = [[0x00959B38]+4], credits held
 *     006A547C  mov ecx, [esi + 8]      ; esi = [0x00959B38], credits needed
 *     006A54C4  cmp dword ptr [ebp - 0x10], eax
 *     006A54C7  jae 0x6a54f0            ; enough of them: get on with it
 *
 * The game does the deciding and the spending; this only puts coins in.
 *
 * ES3_FREE_CREDITS=n starts the cabinet with n credits already in it, for
 * getting to a screen quickly without reaching for the pad.
 */
static int mk_credits(CPU *c)
{
    static int started;
    uint32_t sys, credit, have;
    unsigned coins;

    (void)c;
    sys = rd32(0x00959B38u);
    if (!sys) return 0;
    credit = rd32(sys + 4u);
    if (!credit) return 0;

    coins = es3_coin_take();

    if (!started) {
        const char *e = getenv("ES3_FREE_CREDITS");
        started = 1;
        if (e) coins += (unsigned)atoi(e);
        fprintf(stderr, "[coin] the cabinet wants %u credit(s) per play. The "
                        "coin slot is the 5 key, or a click of either stick "
                        "on a pad (ES3_FREE_CREDITS=n to start with some).\n",
                rd32(sys + 8u));
    }

    if (coins) {
        have = rd32(credit + 0x1Cu) + coins;
        if (have > 99u) have = 99u;
        wr32(credit + 0x1Cu, have);
        fprintf(stderr, "[coin] %u coin(s) in; the cabinet now holds %u "
                        "credit(s) and wants %u.\n",
                coins, have, rd32(sys + 8u));
    }
    return 0;
}

/*
 * One cabinet, and it is this one.
 *
 * Mario Kart DX banks up to four cabinets on a LAN. 0x00676A20 answers how
 * many of them are talking: it walks the four peer slots at [this+0x12194]
 * and counts those whose [+0xC] and [+0xD] are both set. On a desk nothing
 * ever sets them, so the answer is zero - and zero is not the same as one:
 *
 *     0067618C  call 0x676a20
 *     00676191  cmp  eax, 1
 *     00676197  jne  0x6761a2       ; not one: wait, and time out at 60
 *     00676199  mov  byte [eax+0x103], 1   ; exactly one: get on with it
 *
 * The game already knows how to be a single cabinet. It just has to be told
 * it is one, and one is the true answer here: a standalone cabinet counts
 * itself and nobody else. Zero is the answer of a cabinet that cannot even
 * see its own link.
 *
 * Its other two callers draw the operator overlay that prints
 * "number of drive cabinets communicating <%d>", which will now say 1.
 *
 * ES3_NO_CABINET_LINK hands the question back, and then the count is zero
 * and every race waits out the timeout first.
 */
static int mk_one_cabinet(CPU *c)
{
    static int off = -1, said;
    if (off < 0) off = getenv("ES3_NO_CABINET_LINK") != NULL;
    if (off) return 0;
    if (!said) {
        said = 1;
        fprintf(stderr, "[link] the game asked how many drive cabinets are "
                        "talking; saying one, which is this one "
                        "(ES3_NO_CABINET_LINK to answer honestly with none).\n");
    }
    c->eax = 1;
    c->esp += 4;                      /* the return address, as `ret` would */
    return 1;
}

/*
 * The pad is the wheel, as far as the name check is concerned.
 *
 * The game does not take just any game controller as its steering. Having
 * enumerated one, it compares the product name against a single string and
 * only the device that matches becomes the wheel:
 *
 *     007403FE  push 0x8da278       ; "Immersion TouchSense Steering Wheel (USB HID)"
 *     00740403  mov  edi, 0x2d      ; all 45 characters of it
 *     0074040B  call 0x467e20       ; compare
 *     00740418  mov  byte [ebp-0x45], 0   ; different: not the wheel
 *     00740440  cmp  byte [ebp-0x45], 0
 *     00740444  je   0x740451             ; not the wheel: skip it
 *     0074044B  mov  byte [esi+0x10], 1   ; the wheel, and this is it
 *     0074044F  mov  dword ptr [esi], edx
 *
 * That is the cabinet's wheel, an Immersion force-feedback unit. An Xbox pad
 * enumerates perfectly well and fails this by name, which is exactly the
 * symptom: the buttons work, because those come from the generic pad path,
 * and steering has no source at all because no device was ever chosen as the
 * wheel.
 *
 * The callback runs through the thunk planted at 0x0073FF60, so its argument
 * is reachable here: a DIDEVICEINSTANCEW, whose tszProductName is at +560 -
 * dwSize 4, two GUIDs 32, dwDevType 4, then tszInstanceName[260] at 40 and
 * tszProductName[260] at 560, 1100 bytes in all, which is the 0x113 dwords
 * the game copies at 0x0074133E.
 *
 * So give the name the game is looking for to the device it is looking at.
 * Only when it does not already match, so a real Immersion wheel is left
 * alone, and only to the first device, so a second pad does not become a
 * second wheel.
 *
 * ES3_NO_WHEEL_NAME leaves the name alone, and then nothing is the wheel.
 */
static int mk_pad_is_the_wheel(CPU *c)
{
    static const wchar_t want[] = L"Immersion TouchSense Steering Wheel (USB HID)";
    static int off = -1, done;
    uint32_t ddi, name;

    if (off < 0) off = getenv("ES3_NO_WHEEL_NAME") != NULL;
    if (off || done) return 0;

    ddi = rd32(c->esp + 4u);          /* LPCDIDEVICEINSTANCEW */
    if (!ddi) return 0;
    name = ddi + 560u;

    if (wcscmp((const wchar_t *)(uintptr_t)name, want) == 0) {
        done = 1;
        fprintf(stderr, "[wheel] the cabinet's own steering wheel is here; "
                        "leaving its name alone.\n");
        return 0;
    }

    fprintf(stderr, "[wheel] DirectInput offers \"%ls\", and the game only "
                    "accepts a device called\n"
                    "        \"%ls\" as its steering. Calling it that "
                    "(ES3_NO_WHEEL_NAME to stop).\n",
            (const wchar_t *)(uintptr_t)name, want);
    memcpy((void *)(uintptr_t)name, want, sizeof want);
    done = 1;
    return 0;                         /* the game's own callback still runs */
}

/*
 * ES3_TRACE_INPUT: what the game sees when you press something.
 *
 * "Did Start do that, or did the item button advance it anyway" is not
 * answerable by pressing buttons and watching the screen, and it is the
 * question that matters for mapping a pad onto a cabinet that has only
 * SELECT UP/DOWN, ENTER, ITEM and MARIO.
 *
 * 0x00740590 polls one DirectInput device per call. Its argument is the
 * input manager; [mgr+4] is the device array, the records are 0x780 apart,
 * and within one record the poll leaves:
 *
 *     +0x47C  DIJOYSTATE2 as GetDeviceState filled it (0x110 bytes)
 *     +0x4AC  rgbButtons, one byte each, 0x80 when down
 *     +0x59C  how many buttons this device has
 *     +0x5A0  a bitmask the poll rebuilds, bit k set for button k
 *
 * So print the mask and the six axes whenever they change. Press one button
 * at a time and the log names its bit; move one stick and the log names the
 * axis and its range. That is the mapping, measured rather than guessed.
 */
/*
 * Give the pad the range the game's arithmetic expects.
 *
 * 0x00740879 reads the raw axis, subtracts a centre and divides by the double
 * at 0x008E0C30 - which is 1000000000.0, and the clamp just above it compares
 * against the same 1e9. So the wheel this game was built for reports an
 * encoder spanning +/- 1e9, and its enumeration callback at 0x0073FF80 is a
 * bare `mov eax,1; ret 8`: it counts objects and sets no range, because a real
 * cabinet wheel arrives with that range already.
 *
 * A gamepad arrives with 0..65535. Full stick is then 0.000033 of full lock -
 * measured, the wheel moved 0.0000 to 0.0001 across the pad's entire travel -
 * which is a kart that drives straight whatever you do.
 *
 * Rather than scale the numbers behind the game's back, tell DirectInput what
 * range to report: the device pointer in the record is a real one, so
 * SetProperty(DIPROP_RANGE) over the whole device makes dinput8 itself do the
 * scaling and the game's maths is left exactly as written. The device is
 * already acquired by this point and a range cannot be set on an acquired
 * device, so it is unacquired around the call and re-acquired after.
 */
/*
 * Returns 1 when the range is set AND the device is acquired again.
 *
 * The re-acquire is the whole difficulty, and it used to be ignored. An
 * unacquired DirectInput device does not fail loudly: GetDeviceState leaves
 * the caller's buffer alone and returns, so every axis, the d-pad and every
 * button freeze at whatever they last held. That looks like "the pad does
 * nothing" and it looked, for several sessions, like a steering bug.
 *
 * It fails because Acquire needs the window to be foreground, and the first
 * poll happens while the game is still loading. The game never re-acquires,
 * so one early failure is permanent. Measured, with the range call skipped:
 * raw X sweeps 0..65535 and the d-pad reports 0/9000/18000/27000; with it,
 * neither ever changes once.
 *
 * So: say whether it took, and let the caller keep asking.
 */
static int mk_axis_range(uint32_t rec)
{
    struct { uint32_t dwSize, dwHeaderSize, dwObj, dwHow; int32_t lMin, lMax; }
        range;
    void **iface = (void **)(uintptr_t)rd32(rec + 0x44Cu);
    void **vt;
    long hr, ahr;
    static int moaned;
    const char *w = getenv("ES3_WHEEL_RANGE");
    int32_t span = w ? (int32_t)strtol(w, NULL, 0) : 1000000000;

    /* Nothing to retry in either case: no device, or asked not to. */
    if (!iface || getenv("ES3_NO_WHEEL_RANGE")) return 1;
    vt = (void **)*iface;

    range.dwSize = sizeof range;
    range.dwHeaderSize = 16;
    /*
     * The wheel axis only, not the whole device.
     *
     * DIPH_DEVICE set this range on every axis, and only the wheel wants it:
     * 0x00740879 divides X by 1e9, but the pedals at 0x007408DD and
     * 0x007408EB are a bare `fild` - the raw count straight to float, with
     * no scaling at all. Given +/-1e9 they arrive as a billion, which is why
     * the wheel steered and the pedals did nothing.
     *
     * lX is at offset 0 in DIJOYSTATE2, so DIPH_BYOFFSET with dwObj 0 is the
     * wheel and leaves the pedals at the range their device reports.
     */
    range.dwObj = 0;                   /* DIJOYSTATE2.lX */
    range.dwHow = 1;                   /* DIPH_BYOFFSET */
    range.lMin = -span;
    range.lMax = span;

    ((long (__stdcall *)(void *))vt[8])(iface);            /* Unacquire */
    hr = ((long (__stdcall *)(void *, const void *, const void *))vt[6])(
             iface, (const void *)4 /* DIPROP_RANGE */, &range);
    ahr = ((long (__stdcall *)(void *))vt[7])(iface);      /* Acquire */

    if (hr < 0 || ahr < 0) {
        if (!moaned) {
            moaned = 1;
            fprintf(stderr,
                "[in] the +/-%d axis range did not take: SetProperty %08lX, "
                "Acquire %08lX.\n"
                "     An unacquired device reports nothing at all - no axes, "
                "no d-pad, no buttons -\n"
                "     so this is asked again until it takes "
                "(ES3_NO_WHEEL_RANGE to stop asking).\n",
                span, (unsigned long)hr, (unsigned long)ahr);
            fflush(stderr);
        }
        return 0;
    }

    fprintf(stderr, "[in] asked the pad for a +/-%d axis range, which is what "
                    "the game divides by: accepted, and re-acquired (hr %08lX)\n",
            span, (unsigned long)hr);
    fflush(stderr);
    return 1;
}

/*
 * Give the game two pedals it can tell apart.
 *
 * Measured, and the measurement is the reason this is a vtable hook and not
 * another write into the record:
 *
 *     gas 0 (raw Y 0)   brake 0 (raw Z 32767)   at rest
 *     gas 0 (raw Y 0)   brake 0 (raw Z 65408)   a trigger pulled
 *
 * An XInput pad seen through DirectInput reports BOTH triggers on ONE axis -
 * Z, centred at 32767 - and nothing at all on Y. The two pedals are already
 * a single number by the time DirectInput hands them over, so no amount of
 * work further down can separate them again: the information is gone.
 *
 * GetDeviceState is where it is still recoverable. XInput reports the two
 * triggers separately, jvs.c already reads them, and this puts them back on
 * the two axes the game expects before the poll at 0x007408DD converts them.
 * Writing the converted floats afterwards was the other option and is worse:
 * the poll recomputes them from the raw axes every frame, so it becomes a
 * race between two writers for the same field.
 *
 * Slot 9 of IDirectInputDevice8, on a copy of the vtable - the real one is
 * shared by every device dinput8 hands out, and this must only affect the
 * one the game steers with.
 *
 * ES3_NO_PEDALS leaves the device alone.
 */
typedef long (__stdcall *ES3_GetDeviceState)(void *, unsigned long, void *);
static ES3_GetDeviceState g_real_gds;
static void *g_pedal_vtbl[32];       /* IDirectInputDevice8 has exactly 32 */

static long __stdcall mk_get_device_state(void *self, unsigned long n, void *out)
{
    long hr = g_real_gds(self, n, out);
    /* DIJOYSTATE2 begins lX, lY, lZ as LONGs, so the pedals are [1] and [2].
     * Only when the buffer is really that shape - a caller asking for a
     * smaller format gets what the device said. */
    if (hr >= 0 && out && n >= 12u) {
        long *js = (long *)out;
        /* Full scale, not a guess at one. 1000 got the raw axis moving and
         * the float the game derives from it stayed 0, which says the value
         * is being measured against calibration bounds rather than used. A
         * cabinet's pedal is a 16-bit JVS analog channel, so that is the
         * range the bounds will have been written for.
         * ES3_PEDAL_SCALE overrides it while this is still being fitted. */
        static long span = 0;
        if (!span) {
            const char *e = getenv("ES3_PEDAL_SCALE");
            span = e ? strtol(e, NULL, 0) : 65535;
        }
        js[1] = (long)(g_pedal_gas   * (float)span);   /* accelerator */
        js[2] = (long)(g_pedal_brake * (float)span);   /* brake */

        /* What we were handed and what we wrote, whenever either moves.
         * The pad is known good - both triggers reach 255 in XInput - and
         * the brake half of this works, so the gas half failing between two
         * adjacent lines is worth seeing rather than reasoning about. */
        {
            static float lg = -1.0f, lb = -1.0f;
            if (g_pedal_gas != lg || g_pedal_brake != lb) {
                lg = g_pedal_gas; lb = g_pedal_brake;
                fprintf(stderr, "[in] pedals in: gas=%.3f brake=%.3f -> "
                                "lY=%ld lZ=%ld (n=%lu)\n",
                        g_pedal_gas, g_pedal_brake, js[1], js[2], n);
                fflush(stderr);
            }
        }
    }
    return hr;
}

static void mk_hook_pedals(uint32_t rec)
{
    void **iface = (void **)(uintptr_t)rd32(rec + 0x44Cu);
    void **vt;
    unsigned i;

    if (!iface || g_real_gds || !g_mk_pedals) return;
    vt = (void **)*iface;
    if (!vt) return;
    (void)i;

    /*
     * The one slot, in place - NOT a copy of the table with the pointer
     * swapped to it. That was tried and it killed the device outright: no
     * steering, no buttons, only the JVS coin still arriving. dinput8
     * evidently identifies its objects through that pointer, so replacing it
     * makes the device something it no longer recognises.
     *
     * Writing the slot leaves the object's identity alone. The table is in
     * dinput8's read-only data, hence VirtualProtect; and it is shared by
     * every device the DLL hands out, so the wrapper has to be harmless to
     * the ones this is not aimed at - which it is, because it only rewrites
     * two axes of a DIJOYSTATE2-sized buffer.
     */
    {
        DWORD old = 0;
        if (!VirtualProtect(&vt[9], sizeof vt[9], PAGE_READWRITE, &old)) {
            fprintf(stderr, "[in] could not make the DirectInput vtable "
                            "writable; pedals stay as the pad reports them\n");
            return;
        }
        g_real_gds = (ES3_GetDeviceState)vt[9];
        vt[9] = (void *)mk_get_device_state;
        VirtualProtect(&vt[9], sizeof vt[9], old, &old);
    }

    fprintf(stderr, "[in] the pad reports both triggers on one axis, so the "
                    "game cannot tell the pedals apart; putting them back on "
                    "their own axes in GetDeviceState (ES3_NO_PEDALS to "
                    "stop).\n");
    fflush(stderr);
}

static int mk_input_trace(CPU *c)
{
    static int off = -1, said;
    static uint32_t last_btn[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu,
                                    0xFFFFFFFFu, 0xFFFFFFFFu };
    static int32_t last_ax[4][6];
    static uint32_t last_pov[4] = { 0, 0, 0, 0 };
    uint32_t mgr, base, n, k;

    if (off < 0) off = getenv("ES3_TRACE_INPUT") == NULL;

    /* The range fix runs whether or not anyone is watching: it is the fix,
     * not the trace. Once per device, after the game has enumerated and
     * acquired it - which is exactly when this poll first runs. */
    {
        static int ranged, wait;
        uint32_t m = rd32(c->esp + 4u);
        /* Once a poll is far too often to retry a device round-trip, and the
         * thing being waited for - the window reaching the foreground - takes
         * seconds. A second between attempts at 60Hz. */
        if (!ranged && m && wait-- <= 0) {
            uint32_t b = rd32(m + 4u), cnt = rd32(m + 8u), i;
            wait = 60;
            if (b && cnt && cnt <= 4u) {
                ranged = 1;
                for (i = 0; i < cnt; i++) {
                    if (!mk_axis_range(b + i * 0x780u)) ranged = 0;
                    mk_hook_pedals(b + i * 0x780u);
                }
            }
        }
    }

    if (off) return 0;

    mgr = rd32(c->esp + 4u);          /* the return address is at [esp] */
    if (!mgr) return 0;
    base = rd32(mgr + 4u);
    n = rd32(mgr + 8u);
    if (!base || n > 4u) return 0;

    /*
     * Nought controllers is the single most wasteful state this runtime can
     * be in, and it is silent. The game enumerates once, at startup: a pad
     * asleep at that instant leaves the whole run with no input - buttons
     * included - which looks exactly like a broken build and has cost
     * several test runs already. Say it, once, unmissably.
     */
    if (!n) {
        static int moaned;
        if (!moaned) {
            moaned = 1;
            fprintf(stderr,
                "\n[in] THE GAME FOUND NO CONTROLLER.\n"
                "     It enumerates once, at startup, so nothing will work "
                "this run - buttons or steering.\n"
                "     Wake the pad (press its button until the ring is "
                "solid) and start the game again.\n\n");
            fflush(stderr);
        }
        return 0;
    }

    /*
     * Whether this device was designated THE WHEEL, which is the question
     * the steering consumer asks and nothing has yet answered.
     *
     * 0x0074044B sets mgr+0x10 to 1 and mgr+0 to the record when the product
     * name matches the Immersion string, and 0x0063D07A reads mgr+0 back and
     * refuses to load the wheel unless that record's state at +0x590 is
     * non-zero. All of it is settled at startup, so it can be reported from
     * attract mode - no race, no driving, which matters when an awake pad is
     * the scarce resource.
     */
    {
        static int told;
        uint32_t sing = mk_readable(0x00959B54u, 4) ? rd32(0x00959B54u) : 0u;
        uint32_t smgr = mk_readable(sing + 0x0Cu, 4) ? rd32(sing + 0x0Cu) : 0u;
        if (!told && mk_readable(smgr, 0x780u)) {
            uint32_t wrec = rd32(smgr);
            told = 1;
            fprintf(stderr, "[steer] designated wheel: record %08X, flag %u, "
                            "count %u\n", wrec, rd32(smgr + 0x10u),
                    rd32(smgr + 8u));
            if (mk_readable(wrec, 0x780u))
                fprintf(stderr, "[steer]   its state +0x590 = %u (0 means the "
                                "wheel is never loaded), mode +0x77C = %u\n",
                        rd32(wrec + 0x590u), rd32(wrec + 0x77Cu));
            else
                fprintf(stderr, "[steer]   no record designated - the wheel "
                                "can never be read\n");
            fflush(stderr);
        }
    }

    if (!said) {
        said = 1;
        fprintf(stderr, "[in] manager %08X, %u device(s) at %08X, "
                        "records 0x780 apart\n", mgr, n, base);
        for (k = 0; k < n; k++) {
            uint32_t rec = base + k * 0x780u;
            fprintf(stderr, "[in]   device %u: iface %08X state %u "
                            "buttons %u axes %u\n", k,
                    rd32(rec + 0x44Cu), rd32(rec + 0x590u),
                    rd32(rec + 0x59Cu), rd32(rec + 0x598u));
        }
    }

    {   /* The layer above: [[0x00959B54]+4]+0x44 is what the game tests for
         * its own actions (0x20 and 0x40 are two of them). Printing it beside
         * the raw press is the bridge between "a button arrived" and "the
         * game did something". */
        static uint32_t last_act = 0xFFFFFFFFu;
        uint32_t sing = rd32(0x00959B54u), act;
        if (sing) {
            uint32_t mgr2 = rd32(sing + 4u);
            if (mgr2) {
                act = rd32(mgr2 + 0x44u);
                if (act != last_act) {
                    fprintf(stderr, "[in] action word %08X\n", act);
                    last_act = act;
                }
            }
        }
    }

    for (k = 0; k < n; k++) {
        uint32_t rec = base + k * 0x780u, btn = rd32(rec + 0x5A0u);
        int i, moved = 0;
        int32_t ax[6];
        for (i = 0; i < 6; i++) {
            ax[i] = (int32_t)rd32(rec + 0x47Cu + 4u * (uint32_t)i);
            if (ax[i] - last_ax[k][i] > 3000 || last_ax[k][i] - ax[i] > 3000)
                moved = 1;
        }
        {   /* rgdwPOV is DIJOYSTATE2 + 0x20: six axes, two sliders, then
             * four hats. An Xbox d-pad arrives here, not in the buttons,
             * which is why a d-pad can do nothing while buttons work. */
            /*
             * What the game actually steers with.
             *
             * 0x00740879 reads the raw X, subtracts a centre from a
             * calibration record and divides by a range, then stores the
             * result at +0x62C - so THIS is the wheel, and the raw axis is
             * only its input. Printing both says whether a perfect axis is
             * being turned into a bad wheel, which is the whole question.
             */
            {
                static uint32_t last_norm[4];
                uint32_t nrm = rd32(rec + 0x62Cu);
                if (nrm != last_norm[k]) {
                    float f; memcpy(&f, &nrm, 4);
                    last_norm[k] = nrm;
                    /* And the pedals, which are the same story one field
                     * along: 0x007408DD and 0x007408EB convert the raw Y and
                     * Z straight to float with no scaling, and the game then
                     * compares them against calibration bounds rather than a
                     * constant. So print both halves - the raw count and what
                     * it became - because guessing a range is what has cost
                     * this the most time. */
                    {
                        /* The per-axis calibration block, once.
                         *
                         * 0x00740240 zeroes four runs of eight floats from
                         * +0x5AC in steps of 0x20 - one run per axis - and
                         * 0x00740A67 then normalises each axis as
                         * (value - a) / b out of them. Zeroed bounds would
                         * turn any pedal reading into 0 however large it is,
                         * which is exactly what a full-scale 65535 doing
                         * nothing looks like. Printed rather than assumed. */
                        {
                            static int cal;
                            if (!cal) {
                                int ax, j;
                                cal = 1;
                                for (ax = 0; ax < 3; ax++) {
                                    char line[160]; int n = 0;
                                    for (j = 0; j < 8; j++) {
                                        uint32_t w = rd32(rec + 0x5ACu + ax * 0x20u + j * 4u);
                                        float fv; memcpy(&fv, &w, 4);
                                        n += sprintf(line + n, "%.1f ", fv);
                                    }
                                    fprintf(stderr, "[in] axis %d calib: %s\n", ax, line);
                                }
                                fflush(stderr);
                            }
                        }
                        uint32_t g = rd32(rec + 0x630u), b = rd32(rec + 0x634u);
                        float gf, bf;
                        memcpy(&gf, &g, 4); memcpy(&bf, &b, 4);
                        fprintf(stderr,
                            "[in] dev%u wheel %.4f (raw X %d) | gas %.0f "
                            "(raw Y %d) brake %.0f (raw Z %d)\n",
                            k, f, (int)rd32(rec + 0x47Cu),
                            gf, (int)rd32(rec + 0x480u),
                            bf, (int)rd32(rec + 0x484u));
                    }
                }
            }
            uint32_t pov = rd32(rec + 0x47Cu + 0x20u);
            if (pov != last_pov[k]) {
                fprintf(stderr, "[in] dev%u pov %08X (%s)\n", k, pov,
                        pov == 0xFFFFFFFFu ? "centred" : "pushed");
                last_pov[k] = pov;
            }
        }
        if (btn != last_btn[k]) {
            /* Bits above the ten a pad really has are synthesised by the poll
             * from combinations, and they are the cabinet switches a pad does
             * not have: 0x1000 Back+Start, 0x2000 Back+RB, 0x4000 Back alone,
             * 0x8000 Back+B, 0x10000 Back+X, 0x20000 Back+Y, 0x40000 Back+LB,
             * 0x80000 R3+L3. Say so, because that is the whole point. */
            static const struct { uint32_t bit; const char *how; } COMBO[] = {
                { 0x1000u,  "Back+Start" }, { 0x2000u,  "Back+RB" },
                { 0x4000u,  "Back" },       { 0x8000u,  "Back+B" },
                { 0x10000u, "Back+X" },     { 0x20000u, "Back+Y" },
                { 0x40000u, "Back+LB" },    { 0x80000u, "R3+L3" },
            };
            size_t q;
            for (q = 0; q < sizeof COMBO / sizeof COMBO[0]; q++)
                if ((btn & COMBO[q].bit) && !(last_btn[k] & COMBO[q].bit))
                    fprintf(stderr, "[in] *** %s -> synthesised bit %X ***\n",
                            COMBO[q].how, COMBO[q].bit);
            fprintf(stderr, "[in] dev%u buttons %08X", k, btn);
            for (i = 0; i < 32; i++)
                if (btn & (1u << i)) fprintf(stderr, " b%d", i);
            fprintf(stderr, "\n");
            last_btn[k] = btn;
        }
        if (moved) {
            fprintf(stderr, "[in] dev%u axes X=%d Y=%d Z=%d Rx=%d Ry=%d Rz=%d\n",
                    k, ax[0], ax[1], ax[2], ax[3], ax[4], ax[5]);
            for (i = 0; i < 6; i++) last_ax[k][i] = ax[i];
        }
    }
    return 0;
}

/*
 * Did DirectInput find the controller?
 *
 * 0x00740090 has two exits that both return 1, and they mean opposite
 * things: with no IDirectInput8 at [0x00952CB4] it sets a bit and leaves,
 * and with one it enumerates DI8DEVCLASS_GAMECTRL. Telling them apart from
 * outside is impossible and the difference is the whole question, so say
 * which at the point it is decided.
 */
static int mk_dinput_note(CPU *c)
{
    static int said;
    uint32_t di = rd32(0x00952CB4u);
    (void)c;
    if (!said) {
        said = 1;
        if (di)
            fprintf(stderr, "[dinput] the game has DirectInput at %08X and is "
                            "about to enumerate game controllers\n", di);
        else
            fprintf(stderr, "[dinput] the game has no DirectInput object, so "
                            "it will not look for a controller at all\n");
    }
    /*
     * And the synthetic controller attaches here, in this hook rather than
     * its own.
     *
     * 0x00740090 already had a hook, and es3_bind_guest keeps the first
     * binding for an address - so a second one for the same VA is simply
     * dead. It was bound, it built, it ran, and it printed nothing at all,
     * which took a while to tell apart from a hook that had fired and found
     * nothing to do.
     */
    es3_synthpad_attach();
    return 0;
}

/*
 * The PCB startup checklist, as text.
 *
 * 0x005BF900 does not draw anything - it appends one entry to the list the
 * startup screen renders: {string, colour, x, y}, five dwords at stride 20
 * from [this+0x7C]. Every check passes x = 0x1F4, so every VALUE lands in the
 * same column, and the labels are drawn wide enough to run straight into it.
 * On screen the result is a status covered by the label to its left, which is
 * unreadable exactly when it matters - it is the line that says which check
 * failed.
 *
 * So print it. The arguments are still on the stack at entry, before the
 * prologue: y at [esp+4], the string at [esp+8], the colour at [esp+0xC].
 * The string is UTF-16, and the colour is worth having because the game uses
 * 0x3B for a result it is happy with and 0x3F or 0x40 for one it is not.
 *
 * ES3_NO_CHECKLIST turns it off.
 */
static int mk_trace_check(CPU *c)
{
    static int off = -1;
    uint32_t str;

    if (off < 0) off = getenv("ES3_NO_CHECKLIST") != NULL;
    if (off) return 0;
    str = A32(1);

    /* Copied out a code unit at a time rather than handed to %ls.
     *
     * %ls abandons the whole conversion the moment one unit will not convert
     * in the current locale, and these strings are Japanese. The first line
     * that hit one printed no text AND no newline, so every entry after it ran
     * onto the same line - unreadable in exactly the place it was needed. */
    {
        char buf[128];
        unsigned i = 0;
        if (str) {
            const unsigned short *w = (const unsigned short *)(uintptr_t)str;
            for (; i + 1 < sizeof buf; i++) {
                unsigned ch = w[i];
                if (!ch) break;
                buf[i] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '.';
            }
        }
        buf[i] = 0;
        /* The caller, which is the thing actually worth knowing.
         *
         * Four functions push the same y for this row, and picking the one
         * that looked right cost three builds: a hook went on 0x005BEA80,
         * never fired, and the row kept saying OFF. The return address is at
         * [esp] on entry and names the row's owner outright. */
        fprintf(stderr, "[check] y=%-4u x=%-4u colour=%-3u from %08X  %s\n",
                A32(0), c->edx, A32(2), rd32(c->esp), str ? buf : "(null)");
    }
    return 0;                         /* the game's own append still runs */
}

/*
 * The drive board, which is the other end of a serial cable that is not here.
 *
 * 0x005BEBD0 is the drive-unit task, and it waits the same way the camera did:
 *
 *     005BED29  cmp dword [ebx+0x70], 0x12c0   ; four thousand eight hundred
 *     005BED30  jbe 0x5bed5c                   ; frames, eighty seconds
 *     005BED3C  cmp byte [[edi+0x180]+0x49], 0 ; did the board ever answer
 *     005BED40  jne 0x5bed5c                   ; yes: no error
 *     005BED4E  push 0x60                      ; no: E22-12, STR PCB comms
 *
 * and E22-12, like E08-01 and E05-55 before it, is a mode whose entry in the
 * table at 0x00871A10 begins with 1 - so filing it stops the task tick and
 * nothing is drawn again.
 *
 * The byte at [board+0x49] is set by the serial driver when the board speaks.
 * It never does: ES3_TRACE_JVS shows the game opening \.\COM1 and posting a
 * three-byte overlapped read over and over without ever writing, so the board
 * is expected to talk first and jvs.c, which answers requests, has nothing to
 * answer. Standing in for the flag is the same trade as answering the I/O
 * board count: the honest answer on a machine playing the part of a cabinet is
 * that the board is there.
 *
 * The object arrives in ecx; the board hangs off the system object at
 * 0x00959B38, which is where 0x005BED32 reads it from.
 *
 * ES3_NO_DRIVE_BOARD leaves it to the serial port.
 */
static int mk_drive_board_connected(CPU *c)
{
    static int off = -1, said;
    uint32_t sys, board;

    if (off < 0) off = getenv("ES3_NO_DRIVE_BOARD") != NULL;
    if (off) return 0;
    sys = rd32(0x00959B38u);
    board = sys ? rd32(sys + 0x180u) : 0;
    if (board && rd8(board + 0x49u) == 0) {
        wr8(board + 0x49u, 1);
        if (!said) {
            said = 1;
            fprintf(stderr, "[board] the drive board never answered the serial "
                            "port; saying it is connected "
                            "(ES3_NO_DRIVE_BOARD).\n");
        }
    }
    return 0;                         /* the game's own task still runs */
}


/*
 * The cabinet's security dongle, which a desktop has no slot for.
 *
 * The last gate in the boot is at 0x005BF516, and it is two conditions:
 *
 *     005BF516  cmp dword [ecx+0x90], 0x67       ; All.Net said OK
 *     005BF52A  cmp byte [[0x959B5C]+0xcdc], 0   ; and the cabinet is
 *     005BF530  jne 0x5bf5c5                     ; authenticated: carry on
 *     005BF53C  push 0x38                        ; otherwise E05-55
 *
 * The first passes now that allnet.c answers a PowerOn the client accepts.
 * The second is the dongle. 0x005C23C0 opens `F:/dongle.bin` with fopen("rb"),
 * and if it reads eight bytes it copies them over [this+0xCE0]; the
 * constructor then copies that byte to [this+0xCDC], which is what the gate
 * reads. There is no F: drive here, so the read never happens - and the game's
 * own answer to that is at 0x005C254D:
 *
 *     005C254D  mov byte [edi+0xce0], 1
 *
 * a missing dongle reads as authenticated. It does not survive, because
 * 0x005C1ED0 - the cabinet check that also counts I/O boards and validates the
 * serial - runs later, finds [edi+0xcdc] already zero at 0x005C2160 and writes
 * zero over both bytes at 0x005C21F5.
 *
 * So set it where that function will see it: on the way in, before its own
 * first read. An earlier attempt set the same two bytes from the boot task's
 * update and was overwritten a few hundred instructions later by this very
 * function, which ES3_WATCH_MEM named.
 *
 * ES3_NO_DONGLE_OK leaves it alone, which is how to see the panel again.
 */
/* The two places the record lives. They are not always the same object - the
 * board handler next door prints both precisely because they differ on some
 * runs - so write whichever of them is still zero. */
static void mk_say_authenticated(uint32_t edi)
{
    uint32_t slot = rd32(0x00959B5Cu), via = slot ? rd32(slot) : 0;
    if (via && rd8(via + 0x0CDCu) == 0) {
        wr8(via + 0x0CDCu, 1);
        wr8(via + 0x0CE0u, 1);
    }
    if (edi && rd8(edi + 0x0CDCu) == 0) {
        wr8(edi + 0x0CDCu, 1);
        wr8(edi + 0x0CE0u, 1);
    }
}

static int mk_dongle_off(void)
{
    static int off = -1;
    if (off < 0) off = getenv("ES3_NO_DONGLE_OK") != NULL;
    return off;
}

static int mk_cabinet_authenticated(CPU *c)
{
    static int said;
    if (mk_dongle_off()) return 0;
    mk_say_authenticated(c->edi);
    if (!said) {
        said = 1;
        fprintf(stderr, "[board] there is no F:/dongle.bin and no drive to "
                        "put one on; saying the cabinet is authenticated, "
                        "which is what the game says itself when the dongle "
                        "cannot be read (ES3_NO_DONGLE_OK).\n");
    }
    return 0;                         /* the game's own check still runs */
}

/*
 * "Not yet" rather than "no".
 *
 * 0x00679470 answers yes-there-is-a-problem when the ALL.Net client object at
 * [0x0095A894] is null, and 0x005BF4D0 asks it once, a second or two into the
 * boot - before the client has finished resolving, connecting and posting its
 * PowerOn. It gets yes, files E05-55, and puts the boot task into state 3,
 * which nothing moves it out of. The client comes up immediately afterwards
 * and has nowhere to report it.
 *
 * So the only thing held back is the answer given while the object does not
 * exist yet. Once it does, the game's own test stands - including its verdict
 * on [0x0095A850]+0x94, which now reads 0 because the authentication really
 * did happen. This is a race being waited out, not a network being faked; the
 * faking lives in mk_boot_net_state and is off by default.
 *
 * ES3_NO_NET_WAIT hands the question straight back.
 */
static int mk_net_ok(CPU *c)
{
    static int off = -1, said;
    if (off < 0) off = getenv("ES3_NO_NET_WAIT") != NULL;
    if (off) return 0;                /* not handled: the game's own runs */
    if (!mk_dongle_off()) mk_say_authenticated(0);

    /*
     * The client's own verdict, once it has one.
     *
     * 0x00679470 is three tests, and the last of them is the byte at
     * [[0x0095A894]+0xDA4] - the client's running opinion of the network,
     * which 0x004678D0 sets from its argument when something goes wrong later.
     * The first two pass: the client exists and its status word at
     * [[0x0095A850]+0x94] reads 0, which is alAbExInit having succeeded and
     * the PowerOn having been answered.
     *
     * What sets the verdict afterwards is the keepalive against a server that
     * is a hundred lines of C in allnet.c, and it cannot be satisfied by
     * answering harder - the exchange it wants is not in the executable to
     * read. So clear it, and only while the authentication itself is good: if
     * the status word is non-zero the client has a real complaint and the
     * game's own answer stands.
     *
     * The alternative is to keep returning "no problem" from here, which hides
     * all three tests instead of the one. This way 0x00679470 still runs and
     * still decides.
     */
    {
        uint32_t client = rd32(0x0095A894u), sess = rd32(0x0095A850u);
        if (client && sess && rd32(sess + 0x94u) == 0 &&
            rd8(client + 0x0DA4u) != 0) {
            static int told;
            wr8(client + 0x0DA4u, 0);
            if (!told) {
                told = 1;
                fprintf(stderr, "[net] the All.Net client authenticated and "
                                "then decided the network was in trouble; "
                                "clearing its verdict, because the server it "
                                "is talking to is this runtime "
                                "(ES3_NO_NET_WAIT).\n");
            }
        }
    }

    {   /* The three inputs, once, so the answer is never a guess. */
        static int shown;
        uint32_t client = rd32(0x0095A894u), sess = rd32(0x0095A850u);
        if (!shown && client) {
            shown = 1;
            fprintf(stderr, "[net] 0x679470 reads: session %08X status %08X, "
                            "client %08X verdict %02X\n",
                    sess, sess ? rd32(sess + 0x94u) : 0xFFFFFFFFu,
                    client, rd8(client + 0x0DA4u));
        }
    }
    /*
     * And the answer itself, while the authentication is good.
     *
     * Clearing the verdict is not enough on its own: the boot task asks every
     * frame, 0x005BF4D0 goes to state 3 the first time it hears yes, and
     * nothing moves the task out of state 3 again. One frame in which the
     * client had set its verdict and this hook had not yet cleared it is the
     * whole run. So answer no while the session status at [[0x95A850]+0x94]
     * reads 0 - which is alAbExInit having succeeded and PowerOn having been
     * answered - and hand the question back the moment it does not.
     */
    {
        uint32_t sess = rd32(0x0095A850u);
        if (sess && rd32(sess + 0x94u) == 0) {
            static int told;
            if (!told) {
                told = 1;
                fprintf(stderr, "[net] the cabinet is authenticated; answering "
                                "the boot's network question with no, while "
                                "that stays true (ES3_NO_NET_WAIT).\n");
            }
            c->eax = 0;
            c->esp += 4;
            return 1;
        }
    }

    if (rd32(0x0095A894u)) return 0;  /* the client is up; ask it, not us */
    if (!said) {
        said = 1;
        fprintf(stderr, "[net] the boot asked about the network before the "
                        "All.Net client existed; saying not-a-problem until "
                        "it does (ES3_NO_NET_WAIT to answer honestly).\n");
    }
    c->eax = 0;                       /* al = 0: no problem */
    c->esp += 4;                      /* the return address, as `ret` would */
    return 1;
}

/*
 * The cabinet's network state, set where the boot task is about to read it.
 *
 * 0x005BF340 is the boot task's update. Its state is [this+0x60], and in
 * state 1 it reaches 0x005BF516, which is where the boot either continues or
 * stops for good:
 *
 *     005BF516  cmp dword [ecx+0x90], 0x67   ; All.Net said OK
 *     005BF51D  jne ...
 *     005BF52A  cmp byte [[0x959B5C]+0xCDC], 0
 *     005BF530  jne 0x5bf5c5                 ; and authenticated: carry on
 *     005BF53C  push 0x38                    ; otherwise E05-55, and
 *     005BF549  mov [edi+0x60], 3            ; state 3 - the offline screen
 *
 * Nothing ever moves the state back out of 3, so the whole boot turns on one
 * evaluation, a few seconds in. That is why holding these fields down from
 * the watchdog at ten hertz never worked: by the time a poke resolves the
 * chain, the decision has been taken and the state is 3 for ever.
 *
 * A pre-hook does not have that problem. Returning 0 leaves the original to
 * run - see es3_guest_hle_run() - so this sets the three fields the test is
 * about to read, on the same call, every time.
 *
 * What it says is what a cabinet on a working network would have: the last
 * All.Net exchange returned 0x67, there is no pending error, and the
 * authentication record is present. allnet.c is what would produce that if
 * the client ever posted its PowerOn; it does not, and this stands in.
 *
 * ES3_NO_NET_OK leaves all of it alone.
 */
#define ALLNET_OK 0x67u

static int mk_boot_net_state(CPU *c)
{
    static int off = -1, said;
    uint32_t client, slot, obj;

    if (off < 0) off = getenv("ES3_FAKE_NET_OK") == NULL;
    if (off) return 0;

    client = rd32(0x0095A850u);
    if (client) {
        if (rd32(client + 0x90u) != ALLNET_OK) {
            wr32(client + 0x90u, ALLNET_OK);   /* the PowerOn result */
            wr32(client + 0x94u, 0);           /* and no pending error */
            if (!said) {
                said = 1;
                fprintf(stderr, "[net] telling the boot the network is up: "
                                "All.Net result 0x67, cabinet authenticated "
                                "(ES3_NO_NET_OK to leave it).\n");
            }
        }
    }

    slot = rd32(0x00959B5Cu);
    obj = slot ? rd32(slot) : 0;
    if (obj) {
        wr8(obj + 0x0CDCu, 1);                 /* authenticated, and */
        wr8(obj + 0x0CE0u, 1);                 /* the flag it is copied from */
    }
    return 0;                                  /* the game's own update runs */
}

int main(int argc, char **argv)
{
    CPU cpu;

    /* Before anything else, so the child does the work and this process only
     * watches. Does nothing unless ES3_DEBUG is set, and never returns in the
     * parent when it is. */
    es3_debug_self();

    if (argc < 2) {
        fprintf(stderr,
            "usage: %s <MK_AGP3_FINAL.exe>\n"
            "\n"
            "  The executable from a game tree you can already read. None of it\n"
            "  ships here - see the README. Run it from the game tree's own\n"
            "  directory: the game opens Data\\ and DataGlobal\\ by relative\n"
            "  path and will not find them from anywhere else.\n",
            argv[0]);
        return 2;
    }

    /* Unbuffered, because the interesting runs are the ones that die. A
     * redirected stdout is block-buffered, so a fault takes the whole log with
     * it and the last thing you see is from several thousand calls earlier. */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (guest_load(argv[1]) != 0)
        return 1;

    es3_install_crash_handler();

    /* Give the imports bodies. hle_register_all() forwards everything the host
     * has a DLL for and reports what is left, which is the board. */
    hle_register_all();

    /* Guest functions this runtime answers itself - the cabinet, asked
     * for from inside the game rather than through a DLL. */
    es3_bind_guest(0x005C37E0u, mk_trace_error);
    es3_bind_guest(0x005C2C50u, mk_trace_raise);
    es3_bind_guest(0x005C1ED0u, mk_cabinet_authenticated);
    es3_bind_guest(0x0073ECF0u, mk_camera_present);
    es3_bind_guest(0x005BEA80u, mk_camera_off);
    es3_bind_guest(0x005BEBD0u, mk_drive_board_connected);
    es3_bind_guest(0x005BEF80u, mk_steering_off);
    es3_bind_guest(0x005BF900u, mk_trace_check);
    es3_bind_guest(0x005BF120u, mk_card_vendor_done);
    es3_bind_guest(0x006A5140u, mk_attract_note);
    es3_bind_guest(0x005C4A80u, mk_attract_load);
    es3_bind_guest(0x004636A0u, mk_cabinet_boot);
    /* And 0x005BF220, the vendor R/W check, which reads the same byte at
     * 0x005BF2CD and skips the whole network phase when it is zero. ES3_POKE
     * was setting the byte at ten hertz and losing the race, which is the
     * mistake this file already has a paragraph about. */
    es3_bind_guest(0x005BF220u, mk_cabinet_boot);
    es3_bind_guest(0x00678D30u, mk_vendor_link_up);
    es3_bind_guest(0x007CB6AEu, mk_card_memcmp);
    es3_bind_guest(0x007ACD40u, mk_cf_acd40);
    es3_bind_guest(0x007ACDC0u, mk_cf_acdc0);
    es3_bind_guest(0x007ACE40u, mk_cf_ace40);
    es3_bind_guest(0x007AD0E0u, mk_cf_ad0e0);
    es3_bind_guest(0x007AD1D0u, mk_cf_ad1d0);
    es3_bind_guest(0x007AE1E0u, mk_cf_ae1e0);
    es3_bind_guest(0x007AE4A0u, mk_card_field);
    es3_bind_guest(0x007A8590u, mk_io_board_count);
    es3_bind_guest(0x00679470u, mk_net_ok);
    es3_bind_guest(0x005BF340u, mk_boot_net_state);
    es3_bind_guest(0x005BF730u, mk_no_update);
    es3_bind_guest(0x00740090u, mk_dinput_note);
    es3_bind_guest(0x0073FF60u, mk_pad_is_the_wheel);
    es3_bind_guest(0x0073FF90u, mk_wheel_mode);
    /* The environment still chooses what these start as; the Debug menu
     * changes them while it runs. */
    if (getenv("ES3_NO_PEDALS"))        g_mk_pedals = 0;
    if (getenv("ES3_WHEEL_FROM_BOARD")) g_mk_pad_wheel = 0;
    es3_ui_toggle("Pedals from the &triggers", &g_mk_pedals);
    es3_ui_toggle("Steer from the &pad, not the cabinet", &g_mk_pad_wheel);

    es3_bind_guest(0x0063D000u, mk_steer_consumer);
    es3_bind_guest(0x0073FF80u, mk_axis_enum);
    es3_bind_guest(0x00740590u, mk_input_trace);
    es3_bind_guest(0x005C38B0u, mk_credits);
    es3_bind_guest(0x00676A20u, mk_one_cabinet);

    /*
     * The controller, which the game asks DirectInput for itself.
     *
     * 0x004321F0 calls DirectInput8Create and 0x00740090 enumerates
     * DI8DEVCLASS_GAMECTRL, sets a DIJOYSTATE2 data format, takes the device
     * EXCLUSIVE|BACKGROUND on the game's own window and polls it at
     * 0x007405D0 with GetDeviceState into [obj+0x47C] - buttons at +0x4AC,
     * tested a byte at a time against 0x80. It is a complete gamepad path and
     * it is the game's, not a patch DLL's.
     *
     * All of it runs. What never ran was the enumeration callback, because
     * 0x007400DC pushes 0x0073FF60 - a guest address - straight into the real
     * DINPUT8.dll, which calls it as machine code. Planting a jump to its
     * thunk at that address is the whole fix; see es3_plant_callback().
     *
     * ES3_NO_DINPUT leaves it raw, which is how to watch the enumeration find
     * a controller and tell nobody.
     */
    /*
     * And the OTHER enumeration callback, which is why the wheel never moved.
     *
     * Planting 0x0073FF60 got the game a controller. It did not get it any
     * axes, because finding a device is only the first enumeration - having
     * one, 0x007401AF calls EnumObjects through the device vtable's slot 4
     * with flags 3, every axis, and hands DINPUT8.dll a second guest address:
     *
     *     007401A6  push 0x73ff80          ; the per-object callback
     *     007401AC  mov  ecx, [edx + 0x10] ; IDirectInputDevice8::EnumObjects
     *     007401AF  call ecx
     *
     * That one was never planted, and nothing said so: it is not in the
     * planted list and never appears among the [r2l] redirects either, so the
     * real DLL called an address that is not code and the axis walk quietly
     * found nothing. The pad was reporting a perfect X - 0 hard left, 32767
     * centred, 65535 hard right, measured off the wire - to a game that had
     * registered no axis to put it in, so steering sat at its default, which
     * is full lock.
     *
     * Two callbacks, one for devices and one for their objects, and both have
     * to be reachable.
     */
    if (!getenv("ES3_NO_DINPUT")) {
        es3_plant_callback(0x0073FF60u);   /* devices */
        es3_plant_callback(0x0073FF80u);   /* their axes and buttons */
    }

    /*
     * And the drive board's I/O completion, which is the same bug a third
     * time and is why the wheel is crossed out on screen all run.
     *
     * 0x00746580 talks to the board on COM1 with overlapped I/O - the
     * ERROR_IO_PENDING test at 0x0074663A says so - and hands the real
     * kernel32 a completion routine at 0x00745F40:
     *
     *     00746615  push 0x745f40           ; the completion routine
     *     00746627  call dword ptr [0x81d108]
     *     0074662D  test eax, eax
     *
     * That address was never planted and never turns up among the [r2l]
     * redirects either, so no completion ever lands. Measured over one run:
     * the game wrote 231 frames to the board and read back nothing at all,
     * which is a wheel whose position never arrives.
     *
     * Planting it is necessary and not sufficient - jvs.c still answers this
     * port in JVS, which the drive board does not speak - but a routine that
     * cannot be called is the first thing in the way.
     *
     * Off by default, and that is the point rather than caution. Planting it
     * changes the conversation: before, the game wrote 231 frames and posted
     * no reads at all; after, it posts 191 reads and writes nothing, because
     * it is now waiting for the board to answer first. jvs.c answers that
     * port in JVS, the board does not speak JVS, and the boot stops at the
     * system menu waiting for a reply that never makes sense.
     *
     * So this stays behind ES3_DRIVE_CB until the protocol is answered. It is
     * the right fix arriving before the thing it enables - useful for working
     * on the board, and a stall for anyone trying to play.
     */
    if (getenv("ES3_DRIVE_CB")) es3_plant_callback(0x00745F40u);

    guest_init_cpu(&cpu);
    es3_watch_cpu(&cpu);

    printf("[host] entering %s at %#010x (image at %#010x)\n",
           argv[1], guest_entry(), guest_image_base());

    /* The guest does not return here: its exit path is ExitProcess, which the
     * forwarded kernel32 performs for real. Reaching the line below means
     * mainCRTStartup returned, which it does not do. */
    es3_enter_guest(&cpu);

    fprintf(stderr, "[host] the entry point returned - mainCRTStartup should not.\n");
    return 1;
}
