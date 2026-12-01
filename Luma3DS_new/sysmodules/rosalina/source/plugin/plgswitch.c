// ゲームを再起動せずに 3gx を切り替える。
//
// 流れ（Rosalina メニューの「Switch plugin...」から。メニューを閉じたあとにタスクとして動く）
//   1. セレクターで次の 3gx を選び、止める前にできる確認を済ませる（file_loader.c）
//   2. 今のプラグインには知らせず、止めもしない（止めると、プラグインを待つフックの中で
//      ゲームのスレッドが動けなくなる）
//   3. デバッガーでゲームを止め、ゲームのスレッドがプラグインのコードの中にいないことと、
//      スタック全体に戻り先が残っていないことを確かめる（あれば少し動かしてからやり直す）。
//      さらにゲームのメモリ全体（.data/.bss、ヒープ、CRO）を調べ、前のプラグインを指す値が
//      残っていれば警告を出して、続けるか聞く
//   4. ゲームのコード（.text と .rodata）を、起動時に残しておいたもの（/luma/plugins/.textsnap）で
//      書き戻す。前のプラグインが入れたフックや vtable の書き換えはここで全部消える
//   5. 前のプラグインが仕掛けたハードウェアのウォッチポイント・ブレークポイントを外し、ゲームの
//      スレッドの例外ハンドラー（TLS）が前のプラグインを指していれば外す。
//      前のプラグインのスレッドの PC を svcExitThread に向け、止めていたのを解く（動けば終わる）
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

extern u32  g_pluginCodeSize;

// plgloader.c
bool        PluginLoader__ThreadPredicate(u32 *kthread);
extern u32  g_blockMenuOpen;

#define SNAP_PATH           "/luma/plugins/.textsnap"
#define SNAP_MAGIC          0x50414E53  // "SNAP"
#define SNAP_VERSION        2           // 2: .text と、続いていれば .rodata も
#define MAP_VA              0x00100000  // Rosalina 側でゲームのコードを一時的に置く場所（TryToLoadPlugin と同じ）
#define MAP_CHUNK           0x100000    // 一度に付ける大きさ（ページ単位）
#define IO_CHUNK            0x4000      // SD との読み書き 1 回の大きさ

#define MAX_THREADS         64
#define SAFE_RETRIES        40          // ゲームのスレッドがプラグインの中にいたときのやり直し回数
#define START_TIMEOUT_MS    20000       // 新しいプラグインの起動を待つ時間（CTRPF は SD を読むので時間がかかる）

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
    u32     tls;            // 0 = 分からない
    bool    isPlugin;
    CpuRegisters regs;
}   ThreadEntry;

typedef struct
{
    u32     id;
    u32     tls;
}   TlsEntry;

#define THREADVARS_MAGIC    0x21545624  // !TV$（libctru / CTRPF のスレッド。plgloader.c の ThreadPredicate と同じ）
#define TLS_EXC_HANDLER     0x40        // TLS の例外ハンドラー、例外用スタック、例外の情報（libctru の threadOnException）

typedef struct
{
    u32     exeStart, exeEnd;
    u32     heapStart, heapEnd;
    u32     codeStart, codeEnd;     // プラグインの .text
}   PluginRange;

static u8           g_io[IO_CHUNK] __attribute__((aligned(0x1000)));
static u16          g_utf16Path[IFILE_PATH_UNITS];
static bool         g_snapshotOk;
static u64          g_snapshotTid;
static ThreadEntry  g_threads[MAX_THREADS];
static u32          g_threadCount;
static u32          g_threadIds[MAX_THREADS];
static TlsEntry     g_tls[MAX_THREADS];
static u32          g_tlsCount;

// デバッグイベントから、スレッドごとの TLS の場所を覚えておく
static void     RecordEvent(const DebugEventInfo *info)
{
    if (info->type == DBGEVENT_ATTACH_THREAD)
    {
        for (u32 i = 0; i < g_tlsCount; ++i)
            if (g_tls[i].id == info->thread_id)
            {
                g_tls[i].tls = info->attach_thread.thread_local_storage;
                return;
            }
        if (g_tlsCount < MAX_THREADS)
        {
            g_tls[g_tlsCount].id = info->thread_id;
            g_tls[g_tlsCount].tls = info->attach_thread.thread_local_storage;
            ++g_tlsCount;
        }
    }
    else if (info->type == DBGEVENT_EXIT_THREAD)
    {
        for (u32 i = 0; i < g_tlsCount; ++i)
            if (g_tls[i].id == info->thread_id)
            {
                g_tls[i] = g_tls[--g_tlsCount];
                return;
            }
    }
}

static u32      TlsOf(u32 id)
{
    for (u32 i = 0; i < g_tlsCount; ++i)
        if (g_tls[i].id == id)
            return g_tls[i].tls;
    return 0;
}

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

// 控えを取る範囲: .text と、その直後に続いていれば .rodata も（vtable の書き換えも戻すため）
static Result   GetTextRange(Handle process, u32 *addr, u32 *size)
{
    s64     out;
    u32     roAddr, roSize;
    Result  res;

    if (R_FAILED((res = svcGetProcessInfo(&out, process, 0x10005))))
        return res;
    *addr = (u32)out;
    if (R_FAILED((res = svcGetProcessInfo(&out, process, 0x10002))))
        return res;
    *size = (u32)out;
    if (*size == 0 || (*addr & 0xFFF) || (*size & 0xFFF))
        return -1;

    if (R_SUCCEEDED(svcGetProcessInfo(&out, process, 0x10006)))
    {
        roAddr = (u32)out;
        if (R_SUCCEEDED(svcGetProcessInfo(&out, process, 0x10003)))
        {
            roSize = (u32)out;
            if (roAddr == *addr + *size && (roSize & 0xFFF) == 0)
                *size += roSize;
        }
    }
    return 0;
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
        // 付けたゲームのメモリから直接書く（Rosalina のメモリダンプと同じ）
        res = IFile_Write(&f, &total, (const void *)MAP_VA, n, 0);
        if (R_SUCCEEDED(res) && total != n)
            res = -1;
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
        // 付けたゲームのメモリへ直接読む（控えはハッシュで確かめ済み）
        res = IFile_Read(f, &total, (void *)MAP_VA, n);
        if (R_SUCCEEDED(res) && total != n)
            res = -1;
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
    res = svcGetProcessDebugEvent(info, debug);
    if (R_SUCCEEDED(res))
        RecordEvent(info);
    return res;
}

// 止める。res が成功なら、すべてのスレッドが止まっている
static Result   Attach(Handle process, Handle *debug)
{
    DebugEventInfo  info;
    u32             pid;
    Result          res;

    g_tlsCount = 0;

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
    DebugEventInfo info;

    while (R_SUCCEEDED(svcGetProcessDebugEvent(&info, debug)))
        RecordEvent(&info);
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

// スレッドの一覧とレジスターを取る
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
        u32 magic = 0;

        t->id = g_threadIds[i];
        t->regs = ctx.cpu_registers;
        t->tls = TlsOf(t->id);

        // カーネルがプラグインのスレッドを止めるときと同じく、TLS の先頭の印で見分ける。
        // ゲームのスレッドがプラグインの例外ハンドラーを実行中でも（SP はプラグインのメモリ）、
        // ゲームのスレッドとして扱う。TLS が分からないときだけ SP で判断する
        if (t->tls != 0 && R_SUCCEEDED(svcReadProcessMemory(&magic, debug, t->tls, sizeof(magic))))
            t->isPlugin = magic == THREADVARS_MAGIC;
        else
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

// 入れ替えの前に見つかった、前のプラグインを指したまま残るもの
typedef struct
{
    bool    hard;           // ゲームのスレッドがプラグインのコードを実行中（入れ替えると必ず落ちる）
    u32     hardThread, hardPc, hardLr;
    u32     stack;          // ゲームのスレッドのスタックにある、プラグインのコードへの戻り先
    u32     data;           // ゲームの .data / .bss にある、プラグインのコードを指す値（関数ポインター、登録したコールバックなど）
    u32     heap;           // ゲームのヒープにある、プラグインのコードを指す値（参考。偶然の一致が多い）
    u32     cro;            // 後から読み込まれたコード（CRO）にある、プラグインのコードを指す値（フック）
    u32     firstAddr;      // 最初に見つけた場所と値（画面に出す）
    u32     firstValue;
    const char *firstKind;
}   ScanReport;

static void     Note(ScanReport *rep, u32 *counter, const char *kind, u32 addr, u32 value)
{
    if (*counter == 0 && rep->firstKind == NULL)
    {
        rep->firstKind = kind;
        rep->firstAddr = addr;
        rep->firstValue = value;
    }
    ++*counter;
}

// プラグインの .text を指し、ARM なら 4 バイト境界、Thumb なら奇数のもの（関数ポインターになりうる値）
static bool     IsCodePointer(const PluginRange *r, u32 v)
{
    if (v < r->codeStart || v >= r->codeEnd)
        return false;
    return (v & 1) || (v & 3) == 0;
}

// 本当の戻り先か: 直前の命令が関数呼び出し（BL / BLX）になっているか、前のプラグインのコードを読んで確かめる
static bool     IsReturnAddress(Handle debug, const PluginRange *r, u32 v)
{
    if (!IsCodePointer(r, v))
        return false;

    if (v & 1)
    {
        // Thumb: 直前が BLX Rm（16 ビット）か、BL / BLX imm（32 ビット）
        u16 hw[2];
        u32 a = (v & ~1) - 4;
        if (a < r->codeStart || R_FAILED(svcReadProcessMemory(hw, debug, a, sizeof(hw))))
            return false;
        if ((hw[1] & 0xFF87) == 0x4780)
            return true;
        return (hw[0] & 0xF800) == 0xF000 && (hw[1] & 0xC000) == 0xC000;
    }
    else
    {
        // ARM: 直前が BL、BLX imm、BLX Rm
        u32 ins;
        if (v - 4 < r->codeStart || R_FAILED(svcReadProcessMemory(&ins, debug, v - 4, sizeof(ins))))
            return false;
        return (ins & 0x0F000000) == 0x0B000000
            || (ins & 0xFE000000) == 0xFA000000
            || (ins & 0x0FFFFFF0) == 0x012FFF30;
    }
}

// ゲームのスレッドを調べる: 実行中の場所、戻り先、スタック全体
#define STACK_READ_CHUNK    0x200
#define STACK_READ_MAX      0x8000      // スタックの深さの上限（その先は別のデータのことが多い）
static void     ScanThreads(Handle process, Handle debug, const PluginRange *r, ScanReport *rep)
{
    static u32 buf[STACK_READ_CHUNK / 4];

    for (u32 i = 0; i < g_threadCount; ++i)
    {
        const ThreadEntry *t = &g_threads[i];

        if (t->isPlugin)
            continue;

        if (InRange(r, t->regs.pc) || InRange(r, t->regs.lr))
        {
            rep->hard = true;
            rep->hardThread = t->id;
            rep->hardPc = t->regs.pc;
            rep->hardLr = t->regs.lr;
        }

        // スタックは SP から上（呼び出し元の側）へ、読めなくなるところまで。
        // 0x200 バイトずつ区切りに合わせて読むので、ページをまたがない
        u32 addr = t->regs.sp & ~3;
        u32 limit = addr + STACK_READ_MAX;
        MemInfo info;
        PageInfo page;
        if (R_SUCCEEDED(svcQueryProcessMemory(&info, &page, process, addr)) && info.base_addr + info.size < limit)
            limit = info.base_addr + info.size;     // スタックのある領域の外は読まない
        while (addr < limit)
        {
            u32 n = STACK_READ_CHUNK - (addr & (STACK_READ_CHUNK - 1));

            if (R_FAILED(svcReadProcessMemory(buf, debug, addr, n)))
                break;
            for (u32 k = 0; k < n / 4; ++k)
                if (IsReturnAddress(debug, r, buf[k]))
                    Note(rep, &rep->stack, "stack", addr + k * 4, buf[k]);
            addr += n;
        }
    }
}

// ゲームのメモリ全体を調べる。前のプラグインのメモリと、書き戻した .text / .rodata は見ない
static void     ScanMemory(Handle process, const PluginRange *r, ScanReport *rep)
{
    MemInfo     info;
    PageInfo    page;
    s64         out;
    u32         dataStart = 0, dataEnd = 0;

    if (R_SUCCEEDED(svcGetProcessInfo(&out, process, 0x10007)))
    {
        dataStart = (u32)out;
        if (R_SUCCEEDED(svcGetProcessInfo(&out, process, 0x10004)))
            dataEnd = dataStart + (u32)out;
    }

    for (u32 addr = 0x00100000; addr < 0x40000000; )
    {
        if (R_FAILED(svcQueryProcessMemory(&info, &page, process, addr)) || info.size == 0)
            break;

        u32 base = info.base_addr, end = info.base_addr + info.size;
        addr = end;

        if (!(info.perm & MEMPERM_READ))
            continue;
        if ((base < r->exeEnd && end > r->exeStart) || (base < r->heapEnd && end > r->heapStart))
            continue;

        bool isCro = info.state == MEMSTATE_ALIASCODE;
        if (!isCro && info.state != MEMSTATE_PRIVATE && info.state != MEMSTATE_CONTINUOUS
            && info.state != MEMSTATE_ALIASED && info.state != MEMSTATE_ALIAS && info.state != MEMSTATE_LOCKED)
            continue;

        for (u32 off = base; off < end; off += MAP_CHUNK)
        {
            u32 n = end - off > MAP_CHUNK ? MAP_CHUNK : end - off;

            if (R_FAILED(svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, process, off, n, 0)))
                break;

            const u32 *p = (const u32 *)MAP_VA;
            for (u32 k = 0; k < n / 4; ++k)
            {
                u32 v = p[k], a = off + k * 4;

                if (!IsCodePointer(r, v))
                    continue;
                if (isCro)
                    Note(rep, &rep->cro, "CRO code", a, v);
                else if (a >= dataStart && a < dataEnd)
                    Note(rep, &rep->data, ".data/.bss", a, v);
                else
                    ++rep->heap;    // ヒープは偶然の一致が多いので、数えるだけ（警告の理由にしない）
            }
            svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, MAP_VA, n);
        }
    }
}

// 見つかったものを出して、続けるか聞く。true なら続ける
static bool     AskToForce(const ScanReport *rep)
{
    char    buf[160];
    u32     keys;

    if (!menuEnterWhenClosed())
        return false;

    do
    {
        Draw_Lock();
        Draw_ClearFramebuffer();
        Draw_DrawString(10, 10, COLOR_RED, "--- WARNING ---");
        u32 posY = Draw_DrawString(10, 30, COLOR_WHITE,
            "The game still points into the current plugin.\nSwitching now may crash the game.");
        posY += SPACING_Y;
        sprintf(buf, "Return addresses on stacks: %lu", rep->stack);
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "Code pointers in .data/.bss: %lu", rep->data);
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "Code pointers in heaps:     %lu (info)", rep->heap);
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "Hooks in CRO code:          %lu", rep->cro);
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        if (rep->firstKind != NULL)
        {
            sprintf(buf, "First: %s %08lX = %08lX", rep->firstKind, rep->firstAddr, rep->firstValue);
            posY = Draw_DrawString(10, posY + 2 * SPACING_Y, COLOR_YELLOW, buf);
        }
        Draw_DrawString(10, posY + 2 * SPACING_Y, COLOR_WHITE,
            "Heap counts are not used to decide: they often\ninclude data that only looks like pointers.");
        Draw_DrawString(10, 205, COLOR_WHITE, "A: switch anyway");
        Draw_DrawString(10, 216, COLOR_WHITE, "B: cancel (keep the current plugin)");
        Draw_FlushFramebuffer();
        Draw_Unlock();

        keys = waitInput();
    }
    while (!(keys & (KEY_A | KEY_B)) && !menuShouldExit);

    menuLeave();
    return !menuShouldExit && (keys & KEY_A);
}

// 前のプラグインが仕掛けたハードウェアのウォッチポイント・ブレークポイントを外す。
// これらはプロセスではなく CPU の設定なので、プラグインを入れ替えても残り、当たると
// 消えたプラグインの例外ハンドラーへ飛んで落ちる
static void     DisarmDebugHardware(void)
{
    // Luma のウォッチポイント 0 / 1（svcKernelSetState 0x10005 / 0x10006 で付けたもの。BRP4/5 も一緒に外れる）。
    // カーネル拡張は付けていないウォッチポイントには触らない（KernelSetState.c の 0x10004）ので、
    // 何も付いていなくても安全に呼べる
    svcKernelSetState(0x10004, 0);
    svcKernelSetState(0x10004, 1);
}

// ゲームのスレッドの例外ハンドラー（TLS）が前のプラグインを指していたら外す
static u32      ClearExceptionHandlers(Handle debug, const PluginRange *r)
{
    u32 cleared = 0;

    for (u32 i = 0; i < g_threadCount; ++i)
    {
        const ThreadEntry *t = &g_threads[i];
        u32 exc[3];

        if (t->isPlugin || t->tls == 0)
            continue;
        if (R_FAILED(svcReadProcessMemory(exc, debug, t->tls + TLS_EXC_HANDLER, sizeof(exc))))
            continue;
        if (InRange(r, exc[0]) || InRange(r, exc[1]) || InRange(r, exc[2]))
        {
            static const u32 zero[3] = { 0, 0, 0 };
            if (R_SUCCEEDED(svcWriteProcessMemory(debug, zero, t->tls + TLS_EXC_HANDLER, sizeof(zero))))
                ++cleared;
        }
    }
    return cleared;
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

// 切り替えをやめるとき。前のプラグインには何もしていないので、そのまま動き続ける
static void     ResumeOldPlugin(void)
{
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
        range.codeStart = 0x07000000 + sizeof(PluginHeader);
        range.codeEnd = range.codeStart + g_pluginCodeSize;
        if (g_pluginCodeSize == 0 || range.codeEnd > range.exeEnd)
            range.codeEnd = range.exeEnd;
    }

    // 2. 前のプラグインには知らせず、止めもしない。
    //    止めると、プラグインを待つフック（ゲームのスレッドで動く）がプラグインのコードの中で
    //    動けなくなり、入れ替えてよい瞬間が来なくなる。デバッガーで止めればすべてのスレッドが
    //    同時に止まり、やり直すときは全部が普通に動くので、フックは途中で終わる

    // 3. ゲームを止めて、入れ替えてよい瞬間を待つ
    if (R_FAILED((res = Attach(process, &debug))))
    {
        IFile_Close(&snap);
        ResumeOldPlugin();
        ShowMessage("Couldn't stop the game.\nIs the debugger (GDB) attached?", res);
        return;
    }

    // スレッドの位置とスタックは、動かすと変わる。見つからなくなるまでやり直す
    ScanReport rep;
    bool readOk = false;
    for (u32 i = 0; ; ++i)
    {
        memset(&rep, 0, sizeof(rep));
        readOk = R_SUCCEEDED(ReadThreads(process, debug, &range));
        if (readOk)
            ScanThreads(process, debug, &range, &rep);

        // 最後に読んだあとは動かさない（このレジスターの値を後で書き戻すため）
        if (!readOk || (!rep.hard && rep.stack == 0) || i + 1 >= SAFE_RETRIES)
            break;

        Resume(debug);
        svcSleepThread(25 * 1000 * 1000LL);
        if (R_FAILED(BreakAgain(debug)))
        {
            readOk = false;
            break;
        }
    }

    // 新しいプラグインを起動させるスレッド（プラグインのものでない、ID の一番小さいスレッド）
    const ThreadEntry *mainThread = NULL;
    for (u32 i = 0; readOk && i < g_threadCount; ++i)
    {
        const ThreadEntry *t = &g_threads[i];
        if (!t->isPlugin && (t->regs.cpsr & CPSR_IT_MASK) == 0
            && (t->regs.cpsr & CPSR_MODE_MASK) == CPSR_MODE_USER)
        {
            mainThread = t;
            break;
        }
    }

    // 実行中の場所が前のプラグインの中なら、入れ替えると必ず落ちるので続けない
    if (!readOk || rep.hard || mainThread == NULL)
    {
        static char busyMsg[200];
        if (!readOk)
            sprintf(busyMsg, "Couldn't read the game's threads.\nTry again.");
        else if (mainThread == NULL)
            sprintf(busyMsg, "No game thread can start the plugin.\nTry again in a different scene.");
        else
            sprintf(busyMsg, "The game was busy inside the plugin.\nTry again in a different scene.\n\nthread %lu  PC %08lX  LR %08lX",
                    rep.hardThread, rep.hardPc, rep.hardLr);
        Detach(debug);
        IFile_Close(&snap);
        ResumeOldPlugin();
        ShowMessage(busyMsg, 0);
        return;
    }

    // ゲームのメモリに前のプラグインを指すものが残っていないか。あれば続けるか聞く
    ScanMemory(process, &range, &rep);
    if ((rep.stack || rep.data || rep.cro) && !AskToForce(&rep))
    {
        Detach(debug);
        IFile_Close(&snap);
        ResumeOldPlugin();
        return;
    }

    // 4. ゲームのコードを起動時のものに戻す（ここから先は前のプラグインに戻れない）
    res = RestoreText(&snap, process, &snapHdr);
    IFile_Close(&snap);

    // 前のプラグインのウォッチポイント・ブレークポイントと、ゲームのスレッドに付けた例外ハンドラーを外す
    DisarmDebugHardware();
    ClearExceptionHandlers(debug, &range);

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

    // 画面を出すとゲームが止まり、起動中のプラグインも止まってしまうので、起動しなくても何も出さない
    if (*done != 0)
        Flash();
}

// Rosalina メニューの「Switch plugin...」
// メニューを開いたまま、切り替えられない理由を出す
static void     ShowUnavailableInMenu(void)
{
    PluginLoaderContext *ctx = &PluginLoaderCtx;
    char    buf[64];
    u32     posY;

    Draw_Lock();
    Draw_ClearFramebuffer();
    Draw_FlushFramebuffer();
    Draw_Unlock();

    do
    {
        Draw_Lock();
        Draw_DrawString(10, 10, COLOR_TITLE, g_title);
        posY = Draw_DrawString(10, 30, COLOR_WHITE, "No plugin is running in this game right now.");
        posY = Draw_DrawString(10, posY + 2 * SPACING_Y, COLOR_WHITE, "Details:");
        sprintf(buf, "  plugin loader enabled : %s", ctx->isEnabled ? "yes" : "no");
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "  game with plugin      : %s", ctx->target != 0 ? "yes" : "no");
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "  plugin memory         : %s", ctx->memblock.isReady ? "yes" : "no");
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "  status                : %lu", PLG__GetConfigMemoryStatus());
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "  swapped / in HOME     : %s / %s", ctx->pluginIsSwapped ? "yes" : "no", ctx->pluginIsHome ? "yes" : "no");
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        sprintf(buf, "  code saved at start   : %s", g_snapshotOk ? "yes" : "no");
        posY = Draw_DrawString(10, posY + SPACING_Y, COLOR_WHITE, buf);
        Draw_DrawString(10, posY + 2 * SPACING_Y, COLOR_WHITE,
            "Start the game with a plugin selected\nin the plugin selector, then try again.");
        Draw_FlushFramebuffer();
        Draw_Unlock();
    }
    while (!(waitInput() & KEY_B) && !menuShouldExit);
}

void    PluginSwitch__MenuCallback(void)
{
    if (!PluginSwitch__IsAvailable())
    {
        ShowUnavailableInMenu();
        return;
    }

    // メニューを閉じてから、前のプラグインを止めたり新しいものを選んだりする
    // （メニューを開いている間はゲームとプラグインのスレッドが止まっていて、プラグインが返事できない）
    menuRequestClose();
    TaskRunner_RunTask(SwitchTask, NULL, 0);
}
