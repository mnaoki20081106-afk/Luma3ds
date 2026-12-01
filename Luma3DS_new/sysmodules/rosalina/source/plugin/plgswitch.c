// ゲームを再起動せずに 3gx を切り替える。
//
// 流れ（Rosalina メニューの「Switch plugin...」から。メニューを閉じたあとにタスクとして動く）
//   1. セレクターで次の 3gx を選び、止める前にできる確認を済ませる（file_loader.c）
//   2. 今のプラグインに PLG_ABOUT_TO_SWAP を送って返事を待ち、プラグインのスレッドを止める
//      （旧 3DS の HOME メニューでの退避と同じ手順。プラグインはここで設定などを保存できる）
//   3. デバッガーでゲームを止め、ゲームのスレッドがプラグインのコードの中にいないことを確かめる
//      （いたら少し動かしてからやり直す）
//   4. ゲームのコードを、起動時に残しておいたもの（/luma/plugins/.textsnap）で書き戻す。
//      前のプラグインが入れたフックはここで全部消える
//   5. 前のプラグインのスレッドの PC を svcExitThread に向け、止めていたのを解く（動けば終わる）
//   6. プラグイン用メモリを外して新しい 3gx を読み込み、付け直す
//   7. ゲームのメインスレッドの PC を plgSwitchEntry（pluginSwitch.s）に向けて再開する。
//      メインスレッドは起動時と同じく 0x07000100 を呼び、終わったら元の場所に戻る
//
// 起動時との違いをなくすため、新しいプラグインから見える状態は起動時に揃える:
//   - ゲームのコードは起動直後のもの（フックなし）
//   - プラグイン用メモリ（ヒープを含む）は 0 から作り直す
//   - ゲームのメインスレッドで、[sp] に元の先頭 2 命令のアドレスを置いて呼ぶ
//   - プラグインローダーの状態（イベント、退避の設定、メニューのブロック）は初期値

#include <3ds.h>
#include <string.h>
#include <stdio.h>
#include "csvc.h"
#include "plugin.h"
#include "ifile.h"
#include "menu.h"
#include "draw.h"
#include "task_runner.h"
#include "utils.h"

// pluginSwitch.s
void        plgSwitchEntry(void);
void        plgSwitchExitThread(void);
extern u32  g_switchReturnPc;
extern u32  g_switchDone;
extern u32  g_switchSavedGameInstr[2];

// file_loader.c
s32         PluginSwitch__SelectPlugin(u64 tid, const char **err);
Result      PluginSwitch__LoadSelected(u64 tid);
const char *PluginSwitch__GetSelectedPath(void);

// plgloader.c
bool        PluginLoader__ThreadPredicate(u32 *kthread);
void        PLG__WaitForReply(void);
extern u32  g_blockMenuOpen;

#define SNAP_PATH           "/luma/plugins/.textsnap"
#define SNAP_MAGIC          0x50414E53  // "SNAP"
#define SNAP_VERSION        1
#define MAP_VA              0x00100000  // Rosalina 側でゲームのコードを一時的に置く場所（TryToLoadPlugin と同じ）
#define MAP_CHUNK           0x100000    // 一度に付ける大きさ（ページ単位）
#define IO_CHUNK            0x4000      // SD との読み書き 1 回の大きさ

#define MAX_THREADS         64
#define SAFE_RETRIES        40          // ゲームのスレッドがプラグインの中にいたときのやり直し回数
#define STACK_SCAN_BYTES    0x100       // 戻り先が残っていないか見るスタックの範囲
#define START_TIMEOUT_MS    3000        // 新しいプラグインの起動を待つ時間

#define CPSR_THUMB          0x20
#define CPSR_IT_MASK        0x0600FC00
#define CPSR_MODE_MASK      0x1F
#define CPSR_MODE_USER      0x10

typedef struct
{
    u32     magic;
    u32     version;
    u64     tid;
    u32     textAddr;
    u32     textSize;
    u64     hash;
}   SnapHeader;

typedef struct
{
    u32     id;
    bool    isPlugin;
    CpuRegisters regs;
}   ThreadEntry;

typedef struct
{
    u32     exeStart, exeEnd;
    u32     heapStart, heapEnd;
}   PluginRange;

static u8           g_io[IO_CHUNK] __attribute__((aligned(0x1000)));
static u16          g_utf16Path[IFILE_PATH_UNITS];
static bool         g_snapshotOk;
static u64          g_snapshotTid;
static ThreadEntry  g_threads[MAX_THREADS];
static u32          g_threadCount;
static u32          g_threadIds[MAX_THREADS];

static const char  *g_title = "Switch plugin";

// ---------------------------------------------------------------------------
// 画面
// ---------------------------------------------------------------------------

// Rosalina メニューが閉じるのを待ってから出す（DispMessage は開いているときに呼べない）
static void     ShowMessage(const char *message, Result res)
{
    char    code[32];

    if (!menuEnterWhenClosed())
        return;

    Draw_Lock();
    Draw_ClearFramebuffer();
    Draw_DrawString(10, 10, COLOR_TITLE, g_title);
    u32 posY = Draw_DrawString(30, 30, COLOR_WHITE, message);
    if (res != 0)
    {
        sprintf(code, "Error code: 0x%08lX", (u32)res);
        Draw_DrawString(30, posY + 2 * SPACING_Y, COLOR_WHITE, code);
    }
    Draw_DrawString(10, 220, COLOR_TITLE, "B: close");
    Draw_FlushFramebuffer();
    Draw_Unlock();

    while (!(waitInput() & KEY_B) && !menuShouldExit);

    menuLeave();
}

// 起動時と同じ、読み込めた印の画面の点滅
static void     Flash(void)
{
    for (u32 i = 0; i < 64; i++)
    {
        REG32(0x10202204) = 0x01FF9933;
        svcSleepThread(5000000);
    }
    REG32(0x10202204) = 0;
}

// ---------------------------------------------------------------------------
// ゲームのコード（.text）の控え
// ---------------------------------------------------------------------------

static u64      HashWords(u64 hash, const u32 *p, u32 size)
{
    for (u32 i = 0; i < size / 4; ++i)
    {
        hash ^= p[i];
        hash *= 0x100000001B3ULL;
    }
    return hash;
}

static Result   GetTextRange(Handle process, u32 *addr, u32 *size)
{
    s64     out;
    Result  res;

    if (R_FAILED((res = svcGetProcessInfo(&out, process, 0x10005))))
        return res;
    *addr = (u32)out;
    if (R_FAILED((res = svcGetProcessInfo(&out, process, 0x10002))))
        return res;
    *size = (u32)out;
    return (*size == 0 || (*addr & 0xFFF) || (*size & 0xFFF)) ? -1 : 0;
}

static Result   OpenSnap(IFile *f, u32 flags)
{
    return IFile_Open(f, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), IFile_MakeUtf8Path(g_utf16Path, SNAP_PATH), flags);
}

// ゲームのコード全体のハッシュ（ゲームのメモリを付けて読む）
static Result   HashText(Handle process, u32 addr, u32 size, u64 *out)
{
    u64     hash = 0xCBF29CE484222325ULL;
    Result  res;

    for (u32 off = 0; off < size; off += MAP_CHUNK)
    {
        u32 n = size - off > MAP_CHUNK ? MAP_CHUNK : size - off;

        if (R_FAILED((res = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, process, addr + off, n, 0))))
            return res;
        hash = HashWords(hash, (const u32 *)MAP_VA, n);
        svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, n);
    }

    *out = hash;
    return 0;
}

// 起動時（フックを入れる前）に呼ぶ。同じ中身の控えがすでにあれば書き直さない
bool    PluginSwitch__SaveTextSnapshot(Handle process, u64 tid)
{
    SnapHeader  hdr, old;
    IFile       f;
    u64         total;
    Result      res;

    g_snapshotOk = false;
    g_snapshotTid = 0;

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = SNAP_MAGIC;
    hdr.version = SNAP_VERSION;
    hdr.tid = tid;

    if (R_FAILED(GetTextRange(process, &hdr.textAddr, &hdr.textSize))
        || R_FAILED(HashText(process, hdr.textAddr, hdr.textSize, &hdr.hash)))
        return false;

    // 同じものが残っていれば使う
    if (R_SUCCEEDED(OpenSnap(&f, FS_OPEN_READ)))
    {
        bool same = R_SUCCEEDED(IFile_Read(&f, &total, &old, sizeof(old))) && total == sizeof(old)
                    && memcmp(&old, &hdr, sizeof(hdr)) == 0;
        u64 fileSize = 0;

        same = same && R_SUCCEEDED(IFile_GetSize(&f, &fileSize)) && fileSize == sizeof(hdr) + hdr.textSize;
        IFile_Close(&f);
        if (same)
        {
            g_snapshotOk = true;
            g_snapshotTid = tid;
            return true;
        }
    }

    if (R_FAILED(OpenSnap(&f, FS_OPEN_CREATE | FS_OPEN_WRITE)))
        return false;

    // 書いている途中で止まっても使われないよう、ヘッダーは最後に書く
    SnapHeader blank;
    memset(&blank, 0, sizeof(blank));
    res = IFile_Write(&f, &total, &blank, sizeof(blank), 0);

    for (u32 off = 0; R_SUCCEEDED(res) && off < hdr.textSize; off += MAP_CHUNK)
    {
        u32 n = hdr.textSize - off > MAP_CHUNK ? MAP_CHUNK : hdr.textSize - off;

        if (R_FAILED((res = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, process, hdr.textAddr + off, n, 0))))
            break;
        for (u32 pos = 0; R_SUCCEEDED(res) && pos < n; pos += IO_CHUNK)
        {
            memcpy(g_io, (const u8 *)MAP_VA + pos, IO_CHUNK);
            res = IFile_Write(&f, &total, g_io, IO_CHUNK, 0);
            if (R_SUCCEEDED(res) && total != IO_CHUNK)
                res = -1;
        }
        svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, n);
    }

    if (R_SUCCEEDED(res))
        res = IFile_SetSize(&f, sizeof(hdr) + hdr.textSize);
    if (R_SUCCEEDED(res))
    {
        f.pos = 0;
        res = IFile_Write(&f, &total, &hdr, sizeof(hdr), FS_WRITE_FLUSH);
    }
    IFile_Close(&f);

    if (R_FAILED(res))
        return false;

    g_snapshotOk = true;
    g_snapshotTid = tid;
    return true;
}

// 控えを読んでハッシュを確かめる（書き戻す前に、壊れていないことを確かめる）
static Result   VerifySnap(IFile *f, const SnapHeader *hdr)
{
    u64     hash = 0xCBF29CE484222325ULL;
    u64     total;
    Result  res = 0;

    f->pos = sizeof(SnapHeader);
    for (u32 off = 0; off < hdr->textSize; off += IO_CHUNK)
    {
        if (R_FAILED((res = IFile_Read(f, &total, g_io, IO_CHUNK))))
            return res;
        if (total != IO_CHUNK)
            return -1;
        hash = HashWords(hash, (const u32 *)g_io, IO_CHUNK);
    }
    return hash == hdr->hash ? 0 : -1;
}

// 控えを開いて、今のゲームのものか確かめる。先頭 2 命令も取り出す
static Result   OpenAndCheckSnap(IFile *f, Handle process, u64 tid, SnapHeader *hdr)
{
    u32     addr, size;
    u64     total;
    Result  res;

    if (R_FAILED((res = GetTextRange(process, &addr, &size))))
        return res;
    if (R_FAILED((res = OpenSnap(f, FS_OPEN_READ))))
        return res;

    res = IFile_Read(f, &total, hdr, sizeof(*hdr));
    if (R_SUCCEEDED(res) && (total != sizeof(*hdr) || hdr->magic != SNAP_MAGIC || hdr->version != SNAP_VERSION
                             || hdr->tid != tid || hdr->textAddr != addr || hdr->textSize != size))
        res = -1;
    if (R_SUCCEEDED(res))
        res = VerifySnap(f, hdr);
    if (R_SUCCEEDED(res))
    {
        // 起動時の g_savedGameInstr と同じく、ゲームの先頭（0x00100000）の元の命令 2 個
        u32 *instr = (u32 *)PA_FROM_VA_PTR(g_switchSavedGameInstr);

        f->pos = sizeof(SnapHeader);
        res = IFile_Read(f, &total, g_io, 8);
        if (R_SUCCEEDED(res) && total == 8 && addr == 0x00100000)
        {
            instr[0] = ((u32 *)g_io)[0];
            instr[1] = ((u32 *)g_io)[1];
        }
        else if (R_SUCCEEDED(res))
            res = -1;
    }

    if (R_FAILED(res))
        IFile_Close(f);
    return res;
}

// ゲームのコードを控えで書き戻す（ゲームは止めてから呼ぶ）
static Result   RestoreText(IFile *f, Handle process, const SnapHeader *hdr)
{
    u64     total;
    Result  res = 0;

    f->pos = sizeof(SnapHeader);
    for (u32 off = 0; R_SUCCEEDED(res) && off < hdr->textSize; off += MAP_CHUNK)
    {
        u32 n = hdr->textSize - off > MAP_CHUNK ? MAP_CHUNK : hdr->textSize - off;

        if (R_FAILED((res = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, process, hdr->textAddr + off, n, 0))))
            break;
        for (u32 pos = 0; R_SUCCEEDED(res) && pos < n; pos += IO_CHUNK)
        {
            res = IFile_Read(f, &total, g_io, IO_CHUNK);
            if (R_SUCCEEDED(res) && total != IO_CHUNK)
                res = -1;
            if (R_SUCCEEDED(res))
                memcpy((u8 *)MAP_VA + pos, g_io, IO_CHUNK);
        }
        svcFlushEntireDataCache();
        // 外すときにカーネルが命令キャッシュとデータキャッシュを揃える
        svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, n);
    }
    svcInvalidateEntireInstructionCache();
    return res;
}

// ---------------------------------------------------------------------------
// デバッガー
// ---------------------------------------------------------------------------

static Result   WaitDebugEvent(Handle debug, DebugEventInfo *info)
{
    Result res = svcWaitSynchronization(debug, 2000000000LL);

    if (R_FAILED(res))
        return res;
    return svcGetProcessDebugEvent(info, debug);
}

// 止める。res が成功なら、すべてのスレッドが止まっている
static Result   Attach(Handle process, Handle *debug)
{
    DebugEventInfo  info;
    u32             pid;
    Result          res;

    if (R_FAILED((res = svcGetProcessId(&pid, process))))
        return res;
    if (R_FAILED((res = svcDebugActiveProcess(debug, pid))))
        return res;

    for (u32 i = 0; i < 256; ++i)
    {
        if (R_FAILED((res = WaitDebugEvent(*debug, &info))))
            break;
        if (info.type == DBGEVENT_EXCEPTION && info.exception.type == EXCEVENT_ATTACH_BREAK)
            return 0;
        svcContinueDebugEvent(*debug, (DebugFlags)0);
    }

    svcCloseHandle(*debug);
    *debug = 0;
    return R_FAILED(res) ? res : -1;
}

// 溜まっているデバッグイベントを流して動かす（GDB_DetachFromProcess と同じ手順）
static void     Resume(Handle debug)
{
    DebugEventInfo dummy;

    while (R_SUCCEEDED(svcGetProcessDebugEvent(&dummy, debug)));
    while (R_SUCCEEDED(svcContinueDebugEvent(debug, (DebugFlags)0)));
}

static void     Detach(Handle debug)
{
    Resume(debug);
    Resume(debug);
    svcCloseHandle(debug);
}

// 動かしているものをもう一度止める
static Result   BreakAgain(Handle debug)
{
    DebugEventInfo  info;
    Result          res;

    if (R_FAILED((res = svcBreakDebugProcess(debug))))
        return res;

    for (u32 i = 0; i < 256; ++i)
    {
        if (R_FAILED((res = WaitDebugEvent(debug, &info))))
            return res;
        if (info.type == DBGEVENT_EXCEPTION && info.exception.type == EXCEVENT_DEBUGGER_BREAK)
            return 0;
        svcContinueDebugEvent(debug, (DebugFlags)0);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// スレッドの見分けと、安全に入れ替えられるかの確認
// ---------------------------------------------------------------------------

static bool     InRange(const PluginRange *r, u32 a)
{
    return (a >= r->exeStart && a < r->exeEnd) || (a >= r->heapStart && a < r->heapEnd);
}

// スレッドの一覧とレジスターを取る。スタックがプラグイン用メモリにあるものをプラグインのスレッドとする
static Result   ReadThreads(Handle process, Handle debug, const PluginRange *r)
{
    s32         count = 0;
    Result      res;
    ThreadContext ctx;

    g_threadCount = 0;
    if (R_FAILED((res = svcGetThreadList(&count, g_threadIds, MAX_THREADS, process))))
        return res;
    if (count > MAX_THREADS)
        count = MAX_THREADS;

    for (s32 i = 0; i < count; ++i)
    {
        if (R_FAILED(svcGetDebugThreadContext(&ctx, debug, g_threadIds[i], THREADCONTEXT_CONTROL_CPU_REGS)))
            continue;   // 終わりかけのスレッドなど

        ThreadEntry *t = &g_threads[g_threadCount++];
        t->id = g_threadIds[i];
        t->regs = ctx.cpu_registers;
        t->isPlugin = InRange(r, t->regs.sp);
    }

    // ID の小さい順（最初に作られたメインスレッドが先頭に来る）
    for (u32 i = 1; i < g_threadCount; ++i)
    {
        ThreadEntry tmp = g_threads[i];
        s32 j = (s32)i - 1;
        while (j >= 0 && g_threads[j].id > tmp.id)
        {
            g_threads[j + 1] = g_threads[j];
            --j;
        }
        g_threads[j + 1] = tmp;
    }
    return 0;
}

// ゲームのスレッドがプラグインのコードを実行中、またはそこへ戻る途中なら false
static bool     IsSafeToReplace(Handle debug, const PluginRange *r)
{
    static u32 stack[STACK_SCAN_BYTES / 4];

    for (u32 i = 0; i < g_threadCount; ++i)
    {
        const ThreadEntry *t = &g_threads[i];

        if (t->isPlugin)
            continue;
        if (InRange(r, t->regs.pc) || InRange(r, t->regs.lr))
            return false;
        if (R_SUCCEEDED(svcReadProcessMemory(stack, debug, t->regs.sp & ~3, sizeof(stack))))
        {
            for (u32 k = 0; k < sizeof(stack) / 4; ++k)
                if (stack[k] >= r->exeStart + sizeof(PluginHeader) && stack[k] < r->exeEnd)
                    return false;
        }
    }
    return true;
}

static Result   SetPcCpsr(Handle debug, const ThreadEntry *t, u32 pc, u32 cpsr)
{
    ThreadContext ctx;

    memset(&ctx, 0, sizeof(ctx));
    ctx.cpu_registers = t->regs;
    ctx.cpu_registers.pc = pc;
    ctx.cpu_registers.cpsr = cpsr;
    return svcSetDebugThreadContext(debug, t->id, &ctx, THREADCONTEXT_CONTROL_CPU_SPRS);
}

// ---------------------------------------------------------------------------
// 切り替え
// ---------------------------------------------------------------------------

bool    PluginSwitch__IsAvailable(void)
{
    PluginLoaderContext *ctx = &PluginLoaderCtx;

    return ctx->target != 0 && ctx->memblock.isReady && !ctx->pluginIsSwapped && !ctx->pluginIsHome
           && PLG__GetConfigMemoryStatus() == PLG_CFG_RUNNING;
}

// 止めていた前のプラグインを、何もしなかったことにして動かす（切り替えをやめるとき）
static void     ResumeOldPlugin(void)
{
    PluginLoaderContext *ctx = &PluginLoaderCtx;

    svcControlProcess(ctx->target, PROCESSOP_SCHEDULE_THREADS, 0, (u32)PluginLoader__ThreadPredicate);
    PLG__NotifyEvent(PLG_OK, true);
}

static void     SwitchTask(void *arg)
{
    (void)arg;

    PluginLoaderContext *ctx = &PluginLoaderCtx;
    Handle      process = ctx->target;
    Handle      debug = 0;
    IFile       snap;
    SnapHeader  snapHdr;
    PluginRange range;
    const char *err = NULL;
    u64         tid = 0;
    Result      res;
    bool        safe = false;

    if (!PluginSwitch__IsAvailable())
    {
        ShowMessage("No plugin is running in this game.", 0);
        return;
    }

    svcGetProcessInfo((s64 *)&tid, process, 0x10001);
    if (!g_snapshotOk || g_snapshotTid != tid)
    {
        ShowMessage("The game's original code was not saved at start.\nRestart the game with a plugin once.", 0);
        return;
    }

    // 1. 次の 3gx を選ぶ
    s32 sel = PluginSwitch__SelectPlugin(tid, &err);
    if (sel == 0)
        return;
    if (sel < 0)
    {
        ShowMessage(err ? err : "This plugin can't be used.", 0);
        return;
    }

    // 選んでいる間にゲームが終わっていないか
    if (!PluginSwitch__IsAvailable() || ctx->target != process)
        return;

    // 控えを先に確かめる（ここで駄目なら、まだ何も変えていない）
    if (R_FAILED((res = OpenAndCheckSnap(&snap, process, tid, &snapHdr))))
    {
        ShowMessage("The saved game code doesn't match.\nRestart the game with a plugin once.", res);
        return;
    }

    // 前のプラグインが使っている範囲（新しいものを読み込む前に取る）
    {
        PluginHeader *old = &ctx->header;
        range.exeStart = 0x07000000;
        range.exeEnd = 0x07000000 + old->exeSize;
        range.heapStart = old->heapVA;
        range.heapEnd = old->heapVA + old->heapSize;
    }

    // 2. 前のプラグインに知らせて止める
    PLG__NotifyEvent(PLG_ABOUT_TO_SWAP, false);
    PLG__WaitForReply();
    svcControlProcess(process, PROCESSOP_SCHEDULE_THREADS, 1, (u32)PluginLoader__ThreadPredicate);

    // 3. ゲームを止めて、入れ替えてよい瞬間を待つ
    if (R_FAILED((res = Attach(process, &debug))))
    {
        IFile_Close(&snap);
        ResumeOldPlugin();
        ShowMessage("Couldn't stop the game.\nIs the debugger (GDB) attached?", res);
        return;
    }

    for (u32 i = 0; i < SAFE_RETRIES; ++i)
    {
        if (R_SUCCEEDED(ReadThreads(process, debug, &range)) && IsSafeToReplace(debug, &range))
        {
            safe = true;
            break;
        }
        Resume(debug);
        svcSleepThread(25 * 1000 * 1000LL);
        if (R_FAILED(BreakAgain(debug)))
            break;
    }

    // 新しいプラグインを起動させるスレッド（プラグインのものでない、ID の一番小さいスレッド）
    const ThreadEntry *mainThread = NULL;
    if (safe)
    {
        for (u32 i = 0; i < g_threadCount; ++i)
        {
            const ThreadEntry *t = &g_threads[i];
            if (!t->isPlugin && (t->regs.cpsr & CPSR_IT_MASK) == 0
                && (t->regs.cpsr & CPSR_MODE_MASK) == CPSR_MODE_USER)
            {
                mainThread = t;
                break;
            }
        }
    }

    if (!safe || mainThread == NULL)
    {
        Detach(debug);
        IFile_Close(&snap);
        ResumeOldPlugin();
        ShowMessage("The game was busy inside the plugin.\nTry again in a different scene.", 0);
        return;
    }

    // 4. ゲームのコードを起動時のものに戻す（ここから先は前のプラグインに戻れない）
    res = RestoreText(&snap, process, &snapHdr);
    IFile_Close(&snap);

    // 5. 前のプラグインのスレッドを終わらせる
    for (u32 i = 0; i < g_threadCount; ++i)
    {
        const ThreadEntry *t = &g_threads[i];
        if (t->isPlugin)
            SetPcCpsr(debug, t, (u32)PA_FROM_VA_PTR(plgSwitchExitThread),
                      t->regs.cpsr & ~(CPSR_THUMB | CPSR_IT_MASK));
    }
    svcControlProcess(process, PROCESSOP_SCHEDULE_THREADS, 0, (u32)PluginLoader__ThreadPredicate);
    // プラグインローダーのイベントを待っているものも起こす（起きたら終わる）
    svcArbitrateAddress(ctx->arbiter, (u32)ctx->plgEventPA, ARBITRATION_SIGNAL, -1, 0);

    if (R_FAILED(res))
    {
        // コードの書き戻しに失敗した。前のプラグインのフックが残っているかもしれないので、
        // プラグイン用メモリは付けたままにして、新しいものは読み込まない
        ctx->eventsSelfManaged = true;
        Detach(debug);
        ShowMessage("Couldn't restore the game's code.\nPlease restart the game.", res);
        return;
    }

    // 6. プラグイン用メモリを作り直す
    MemoryBlock__UnmountFromProcess();

    MemoryBlock__ResetSwapSettings();
    ctx->isSwapFunctionset = false;
    ctx->pluginIsSwapped = false;
    ctx->pluginIsHome = false;
    ctx->error.message = NULL;
    ctx->error.code = 0;
    g_blockMenuOpen = 0;

    if (R_FAILED((res = PluginSwitch__LoadSelected(tid))) || R_FAILED((res = MemoryBlock__MountInProcess())))
    {
        // プラグインなしで続ける。終了時の後片付けでプラグインに知らせないようにする
        ctx->eventsSelfManaged = true;
        Detach(debug);
        ShowMessage(ctx->error.message ? ctx->error.message : "Couldn't load the plugin.", res);
        ctx->error.message = NULL;
        return;
    }

    // 7. メインスレッドに新しいプラグインを起動させる
    {
        u32 *returnPc = (u32 *)PA_FROM_VA_PTR(&g_switchReturnPc);
        u32 *done = (u32 *)PA_FROM_VA_PTR(&g_switchDone);
        u32 cpsr = mainThread->regs.cpsr;

        *returnPc = mainThread->regs.pc | ((cpsr & CPSR_THUMB) ? 1 : 0);
        *done = 0;
        svcFlushEntireDataCache();

        res = SetPcCpsr(debug, mainThread, (u32)PA_FROM_VA_PTR(plgSwitchEntry), cpsr & ~CPSR_THUMB);
    }

    ctx->plgEvent = PLG_OK;
    PLG__SetConfigMemoryStatus(PLG_CFG_RUNNING);
    Detach(debug);

    if (R_FAILED(res))
    {
        ShowMessage("Couldn't start the plugin.\nPlease restart the game.", res);
        return;
    }

    // 起動が終わるのを待つ
    volatile u32 *done = (volatile u32 *)PA_FROM_VA_PTR(&g_switchDone);
    for (u32 ms = 0; ms < START_TIMEOUT_MS && *done == 0; ms += 10)
        svcSleepThread(10 * 1000 * 1000LL);

    if (*done != 0)
        Flash();
    else
        ShowMessage("The plugin was loaded, but the game hasn't started it yet.\nIt will start when the game resumes.", 0);
}

// Rosalina メニューの「Switch plugin...」
void    PluginSwitch__MenuCallback(void)
{
    if (!PluginSwitch__IsAvailable())
        return;

    // メニューを閉じてから、前のプラグインを止めたり新しいものを選んだりする
    // （メニューを開いている間はゲームとプラグインのスレッドが止まっていて、プラグインが返事できない）
    menuRequestClose();
    TaskRunner_RunTask(SwitchTask, NULL, 0);
}
