/* Windows GPU UNLOCK internal boot experiment, 2026-10-20. GPL-2.0-only.
 * Local exact-partition configuration; no ResetSystem. Full-test mode delegates
 * guarded driver release and PCI decode restoration to full-release.c. */
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileInfo.h>
#include "media.h"
#include "flow.h"
#ifdef GU_HEADLESS_RESEARCH
#include "build/headless/child-contract.h"
#elif defined(GU_AUTOMATIC_BOOT)
#include "build/automatic/child-contract.h"
#elif !defined(GU_DIAGNOSTIC_ONLY)
#include "generated.h"
#endif
#include "../unlock/sha256.h"
#ifdef GU_DIAGNOSTIC_ONLY
#include "diagnostic.h"
#endif
#ifdef GU_CONSOLE_PREPARE
#include "prepare-console.h"
#include "console-flow.h"
#ifdef GU_SINGLE_RTX_CONSOLE
#include "research-input.h"
#endif
#ifndef GU_DIAGNOSTIC_ONLY
#error Console prepare must not load the unlock application
#endif
#endif
#ifdef GU_FULL_UNLOCK
#include "diagnostic.h"
#include "full-release.h"
#include "full-flow.h"
#if defined(GU_DIAGNOSTIC_ONLY) || defined(GU_CONSOLE_PREPARE)
#error Full unlock and non-unlock experiments must remain separate builds
#endif
#endif
#if defined(GU_USB_PROBE) && !defined(GU_DIAGNOSTIC_ONLY)
#error GU_USB_PROBE is the read-only diagnostic probe only
#endif

static EFI_GUID LoadedGuid=EFI_LOADED_IMAGE_PROTOCOL_GUID,FsGuid=EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static EFI_GUID PathGuid=EFI_DEVICE_PATH_PROTOCOL_GUID;
#ifndef GU_DIAGNOSTIC_ONLY
static EFI_GUID InfoGuid=EFI_FILE_INFO_ID;
#endif
static EFI_SYSTEM_TABLE *Table;
static EFI_HANDLE Self,OwnDevice,WindowsImage;
#ifndef GU_DIAGNOSTIC_ONLY
static EFI_HANDLE UnlockImage;
#ifdef GU_WINDOWS_IF_UNTOUCHED
static BOOLEAN NoUnlockImage;
/* Unattended boot: this image stops only while the unlock image has not reported a clean end.
 * Every other failure has left the GPU as firmware set it, and goes on to Windows. */
static BOOLEAN UnlockUnclean,WindowsTried;
/* Same mark as unlock/port.h: left before the cold reset that follows an unclean unlock. */
static EFI_GUID FailedUnlockGuid={0x6b1f3c2e,0x4d5a,0x4e7b,{0x9a,0x31,0x5c,0x0e,0x7d,0x22,0xa4,0x18}};
#define GU_FAILED_UNLOCK_NAME L"GpuUnlockFailed"
#endif
#endif
static EFI_FILE_PROTOCOL *Root,*Log;
/* Close each owned handle once, even when the first close fails. A failed
 * close forbids StartImage; retain the first failure for the caller. */
static EFI_STATUS CloseBootFiles(EFI_STATUS *LogStatus,EFI_STATUS *RootStatus) {
  EFI_FILE_PROTOCOL *log=Log,*root=Root;Log=NULL;Root=NULL;
  EFI_STATUS a=log && log->Close?log->Close(log):EFI_INVALID_PARAMETER;
  EFI_STATUS b=root && root->Close?root->Close(root):EFI_INVALID_PARAMETER;
  if(LogStatus)*LogStatus=a;
  if(RootStatus)*RootStatus=b;
  return a!=EFI_SUCCESS?a:b;
}
#ifdef GU_SINGLE_RTX_CONSOLE
static BOOLEAN ResearchOutputDisabled;
#endif

static VOID Say(const CHAR16 *Text) {
#ifdef GU_SINGLE_RTX_CONSOLE
  if(ResearchOutputDisabled)return;
#endif
  if(Table && Table->ConOut)Table->ConOut->OutputString(Table->ConOut,(CHAR16 *)Text);
}
#ifdef GU_FULL_UNLOCK
static VOID ScreenStatus(const char *Event,EFI_STATUS Status) {
  CHAR16 text[160];UINTN n=0;
  while(*Event && n<100)text[n++]=(CHAR16)*Event++;
  const char *label=" status=0x";while(*label)text[n++]=(CHAR16)*label++;
  for(int i=15;i>=0;i--)text[n++]=(CHAR16)"0123456789abcdef"[((UINT64)Status>>(i*4))&15];
  text[n++]='\r';text[n++]='\n';text[n]=0;Say(text);
}
#endif
static VOID Stop(VOID) {
  Say(L"\r\nHANDOFF STOPPED. No reset or automatic retry. Power off and use Windows Boot Manager for recovery.\r\n");
  if(Table && Table->BootServices) {
    if(Table->BootServices->SetWatchdogTimer(0,0,0,NULL)!=EFI_SUCCESS)
      Say(L"WARNING: firmware watchdog could not be disabled.\r\n");
  }
  for(;;)__asm__ volatile("pause");
}
static EFI_STATUS PathFor(EFI_HANDLE Device,EFI_DEVICE_PATH_PROTOCOL **Out) {
  *Out=NULL;
  EFI_STATUS s=Table->BootServices->HandleProtocol(Device,&PathGuid,(VOID **)Out);
  return s==EFI_SUCCESS && *Out?EFI_SUCCESS:EFI_UNSUPPORTED;
}
static EFI_STATUS FindPartition(const EFI_GUID *Guid,EFI_HANDLE *Out) {
  EFI_HANDLE *handles=NULL;UINTN count=0,matches=0;*Out=NULL;
  EFI_STATUS s=Table->BootServices->LocateHandleBuffer(ByProtocol,&FsGuid,NULL,&count,&handles);
  if(s!=EFI_SUCCESS)return s;
  for(UINTN i=0;i<count;i++) {
    EFI_DEVICE_PATH_PROTOCOL *p=NULL;
    if(PathFor(handles[i],&p)==EFI_SUCCESS && GuPathIsPartition(p,Guid)){matches++;*Out=handles[i];}
  }
  if(handles)Table->BootServices->FreePool(handles);
  return matches==1?EFI_SUCCESS:matches?EFI_COMPROMISED_DATA:EFI_NOT_FOUND;
}
static EFI_STATUS FilePath(EFI_HANDLE Device,const CHAR16 *Name,EFI_DEVICE_PATH_PROTOCOL **Out) {
  EFI_DEVICE_PATH_PROTOCOL *base=NULL;UINTN baseBytes=0,chars=0;*Out=NULL;
  EFI_STATUS s=PathFor(Device,&base);
  if(s!=EFI_SUCCESS || !GuInspectPath(base,NULL,&baseBytes,NULL,NULL))return EFI_UNSUPPORTED;
  while(Name[chars] && chars<256)chars++;
  if(!chars || chars==256)return EFI_INVALID_PARAMETER;
  UINTN nodeBytes=4+(chars+1)*sizeof(CHAR16),total=baseBytes-4+nodeBytes+4;
  UINT8 *data=NULL;s=Table->BootServices->AllocatePool(EfiBootServicesData,total,(VOID **)&data);
  if(s!=EFI_SUCCESS || !data)return EFI_OUT_OF_RESOURCES;
  for(UINTN i=0;i<baseBytes-4;i++)data[i]=((UINT8 *)base)[i];
  EFI_DEVICE_PATH_PROTOCOL *node=(VOID *)(data+baseBytes-4);
  node->Type=MEDIA_DEVICE_PATH;node->SubType=MEDIA_FILEPATH_DP;
  node->Length[0]=(UINT8)nodeBytes;node->Length[1]=(UINT8)(nodeBytes>>8);
  for(UINTN i=0;i<(chars+1)*sizeof(CHAR16);i++)((UINT8 *)node)[4+i]=((const UINT8 *)Name)[i];
  EFI_DEVICE_PATH_PROTOCOL *end=(VOID *)((UINT8 *)node+nodeBytes);
  end->Type=END_DEVICE_PATH_TYPE;end->SubType=END_ENTIRE_DEVICE_PATH_SUBTYPE;end->Length[0]=4;end->Length[1]=0;
  *Out=(VOID *)data;return EFI_SUCCESS;
}
static EFI_STATUS OpenLog(VOID) {
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs=NULL;
  EFI_STATUS s=Table->BootServices->HandleProtocol(OwnDevice,&FsGuid,(VOID **)&fs);
  if(s!=EFI_SUCCESS || !fs)return EFI_UNSUPPORTED;
  s=fs->OpenVolume(fs,&Root);if(s!=EFI_SUCCESS || !Root)return EFI_DEVICE_ERROR;
#ifdef GU_AUTOMATIC_BOOT
  for(UINTN i=0;i<1000000;i++) {
#ifdef GU_HEADLESS_RESEARCH
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\HLS000000.TXT";
#else
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\BOOT000000.TXT";
#endif
#else
  for(UINTN i=0;i<100;i++) {
#ifdef GU_FULL_UNLOCK
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\FULL00.TXT";
#elif defined(GU_CONSOLE_PREPARE)
#ifdef GU_SINGLE_RTX_CONSOLE
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\R2C00.TXT";
#else
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\PREP00.TXT";
#endif
#elif defined(GU_DIAGNOSTIC_ONLY)
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\DIAG00.TXT";
#else
    CHAR16 name[]=L"\\RTX3090-UNLOCK\\HANDOFF00.TXT";
#endif
#endif
    UINTN n=0;while(name[n])n++;
#ifdef GU_AUTOMATIC_BOOT
    UINTN number=i;for(UINTN digit=0;digit<6;digit++){name[n-5-digit]=(CHAR16)('0'+number%10);number/=10;}
#else
    name[n-6]=(CHAR16)('0'+i/10);name[n-5]=(CHAR16)('0'+i%10);
#endif
    EFI_FILE_PROTOCOL *existing=NULL;
    s=Root->Open(Root,&existing,name,EFI_FILE_MODE_READ,0);
    if(s==EFI_SUCCESS){if(existing)existing->Close(existing);continue;}
    if(s!=EFI_NOT_FOUND)return s;
    s=Root->Open(Root,&Log,name,EFI_FILE_MODE_READ|EFI_FILE_MODE_WRITE|EFI_FILE_MODE_CREATE,0);
    return s==EFI_SUCCESS && Log?EFI_SUCCESS:EFI_DEVICE_ERROR;
  }
  return EFI_VOLUME_FULL;
}
static EFI_STATUS Record(VOID *Context,const char *Event,EFI_STATUS Status) {
  (void)Context;char text[160];UINTN n=0;
#ifdef GU_FULL_UNLOCK
  if(Status!=EFI_SUCCESS)ScreenStatus(Event,Status);
#endif
#if defined(GU_WINDOWS_IF_UNTOUCHED) && !defined(GU_FULL_UNLOCK) && !defined(GU_DIAGNOSTIC_ONLY)
  /* The log is a record here, not a gate: a full or unwritable volume must not stop the boot. */
  if(!Log)return EFI_SUCCESS;
#else
  if(!Log)return EFI_DEVICE_ERROR;
#endif
  while(*Event && n<100)text[n++]=*Event++;
  const char *label=" status=0x";while(*label)text[n++]=*label++;
  for(int i=15;i>=0;i--)text[n++]="0123456789abcdef"[((UINT64)Status>>(i*4))&15];
  text[n++]='\r';text[n++]='\n';UINTN written=n;
  EFI_STATUS s=Log->Write(Log,&written,text);
#if defined(GU_WINDOWS_IF_UNTOUCHED) && !defined(GU_FULL_UNLOCK) && !defined(GU_DIAGNOSTIC_ONLY)
  if(s==EFI_SUCCESS)(void)Log->Flush(Log);
  return EFI_SUCCESS;
#else
  if(s!=EFI_SUCCESS || written!=n)return EFI_DEVICE_ERROR;
  return Log->Flush(Log);
#endif
}
#ifndef GU_DIAGNOSTIC_ONLY
static EFI_STATUS LoadUnlock(VOID) {
  EFI_FILE_PROTOCOL *file=NULL;
  if(!Root)return EFI_NOT_READY;
#ifdef GU_HEADLESS_RESEARCH
  EFI_STATUS s=Root->Open(Root,&file,L"\\EFI\\WindowsGPUUnlock\\UNLOCK-HEADLESS.EFI",EFI_FILE_MODE_READ,0);
#elif defined(GU_AUTOMATIC_BOOT)
  EFI_STATUS s=Root->Open(Root,&file,L"\\EFI\\WindowsGPUUnlock\\UNLOCK-AUTO.EFI",EFI_FILE_MODE_READ,0);
#else
  EFI_STATUS s=Root->Open(Root,&file,L"\\EFI\\WindowsGPUUnlock\\UNLOCK.EFI",EFI_FILE_MODE_READ,0);
#endif
  if(s!=EFI_SUCCESS || !file)return EFI_NOT_FOUND;
  union {EFI_FILE_INFO info;UINT8 bytes[512];} metadata;UINTN bytes=sizeof(metadata);
  s=file->GetInfo(file,&InfoGuid,&bytes,&metadata);
  UINT8 *data=NULL;
  if(s==EFI_SUCCESS && (bytes<sizeof(EFI_FILE_INFO) || bytes>sizeof(metadata) ||
     metadata.info.Size<sizeof(EFI_FILE_INFO) || metadata.info.Size>bytes ||
     metadata.info.FileSize!=GU_UNLOCK_BYTES || (metadata.info.Attribute&EFI_FILE_DIRECTORY)))s=EFI_BAD_BUFFER_SIZE;
  if(s==EFI_SUCCESS)s=Table->BootServices->AllocatePool(EfiBootServicesData,GU_UNLOCK_BYTES,(VOID **)&data);
  if(s==EFI_SUCCESS && !data)s=EFI_OUT_OF_RESOURCES;
  if(s==EFI_SUCCESS) {
    bytes=GU_UNLOCK_BYTES;s=file->Read(file,&bytes,data);
    if(s==EFI_SUCCESS && bytes!=GU_UNLOCK_BYTES)s=EFI_END_OF_FILE;
  }
  EFI_STATUS closed=file->Close(file);if(s==EFI_SUCCESS)s=closed;
  if(s==EFI_SUCCESS && !GuHashMatches(data,GU_UNLOCK_BYTES,GU_UNLOCK_SHA256))s=EFI_CRC_ERROR;
  EFI_DEVICE_PATH_PROTOCOL *path=NULL;
#ifdef GU_HEADLESS_RESEARCH
  if(s==EFI_SUCCESS)s=FilePath(OwnDevice,L"\\EFI\\WindowsGPUUnlock\\UNLOCK-HEADLESS.EFI",&path);
#else
  if(s==EFI_SUCCESS)s=FilePath(OwnDevice,L"\\EFI\\WindowsGPUUnlock\\UNLOCK.EFI",&path);
#endif
  /* Execute the verified in-memory bytes; never re-open between hash and load. */
  if(s==EFI_SUCCESS)s=Table->BootServices->LoadImage(FALSE,Self,path,data,GU_UNLOCK_BYTES,&UnlockImage);
  if(path)Table->BootServices->FreePool(path);
  if(data)Table->BootServices->FreePool(data);
  if(s!=EFI_SUCCESS)return s;
  EFI_LOADED_IMAGE_PROTOCOL *loaded=NULL;
  s=Table->BootServices->HandleProtocol(UnlockImage,&LoadedGuid,(VOID **)&loaded);
  if(s!=EFI_SUCCESS || !loaded || loaded->DeviceHandle!=OwnDevice)return EFI_COMPROMISED_DATA;
  return EFI_SUCCESS;
}
#endif
static EFI_STATUS Prepare(VOID *Context) {
  (void)Context;EFI_HANDLE own=NULL,windows=NULL;
#if defined(GU_USB_PROBE) || defined(GU_USB_MEDIA)
  /* Probe or unlock from an MBR USB stick: no partition GUID to pin, so the log/child
     volume is the device this image was loaded from, and it must be USB. */
  EFI_DEVICE_PATH_PROTOCOL *ownPath=NULL;BOOLEAN usb=FALSE;
  EFI_STATUS s=PathFor(OwnDevice,&ownPath);
  if(s!=EFI_SUCCESS || !GuInspectPath(ownPath,NULL,NULL,&usb,NULL) || !usb)return EFI_COMPROMISED_DATA;
  own=OwnDevice;
#else
  EFI_STATUS s=FindPartition(&GuInternalPartition,&own);
  if(s!=EFI_SUCCESS || own!=OwnDevice)return EFI_COMPROMISED_DATA;
#endif
  s=FindPartition(&GuWindowsPartition,&windows);
  if(s!=EFI_SUCCESS || windows==own)return EFI_COMPROMISED_DATA;
  s=OpenLog();
#if defined(GU_WINDOWS_IF_UNTOUCHED) && !defined(GU_FULL_UNLOCK) && !defined(GU_DIAGNOSTIC_ONLY)
  /* All hundred names taken, or the volume refuses a new file: go on without a log. */
  if(s!=EFI_SUCCESS){Log=NULL;s=EFI_SUCCESS;}
#endif
  if(s!=EFI_SUCCESS)return s;
  s=Record(NULL,"internal-handoff-v1",EFI_SUCCESS);if(s!=EFI_SUCCESS)return s;
#ifndef GU_DIAGNOSTIC_ONLY
  s=LoadUnlock();
#ifdef GU_WINDOWS_IF_UNTOUCHED
  /* A missing or refused image has touched nothing: Windows, as this boot entry promises. */
  if(s!=EFI_SUCCESS){EFI_STATUS logged=Record(NULL,"unlock-image-refused",s);if(logged!=EFI_SUCCESS)return logged;NoUnlockImage=TRUE;s=EFI_SUCCESS;}
#endif
  if(s!=EFI_SUCCESS)return s;
#endif
  EFI_DEVICE_PATH_PROTOCOL *path=NULL;
  s=FilePath(windows,L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",&path);
  if(s==EFI_SUCCESS)s=Table->BootServices->LoadImage(FALSE,Self,path,NULL,0,&WindowsImage);
  if(path)Table->BootServices->FreePool(path);
  if(s!=EFI_SUCCESS)return s;
  EFI_LOADED_IMAGE_PROTOCOL *loaded=NULL;
  s=Table->BootServices->HandleProtocol(WindowsImage,&LoadedGuid,(VOID **)&loaded);
  return s==EFI_SUCCESS && loaded && loaded->DeviceHandle==windows?EFI_SUCCESS:EFI_COMPROMISED_DATA;
}
#ifndef GU_DIAGNOSTIC_ONLY
#ifndef GU_FULL_UNLOCK
static EFI_STATUS Select(VOID *Context,BOOLEAN *Skip) {
  (void)Context;*Skip=FALSE;
#ifdef GU_WINDOWS_IF_UNTOUCHED
  /* Esc is a courtesy to whoever is at the keyboard. No keyboard, or one that fails, is no reason to stop. */
  if(NoUnlockImage){*Skip=TRUE;return EFI_SUCCESS;}
  /* The last boot ended in an unclean unlock and reset itself: clear the mark and start Windows
     only, so a failure that repeats cannot become a reset loop. The boot after this one tries again. */
  if(Table->RuntimeServices && Table->RuntimeServices->GetVariable && Table->RuntimeServices->SetVariable) {
    UINT8 mark=0;UINTN bytes=sizeof(mark);
    EFI_STATUS found=Table->RuntimeServices->GetVariable(GU_FAILED_UNLOCK_NAME,&FailedUnlockGuid,NULL,&bytes,&mark);
    if(found==EFI_SUCCESS || found==EFI_BUFFER_TOO_SMALL) {
      EFI_STATUS cleared=Table->RuntimeServices->SetVariable(GU_FAILED_UNLOCK_NAME,&FailedUnlockGuid,0,0,NULL);
      (void)Record(NULL,"skip-after-unclean-unlock-mark-cleared",cleared);
      Say(L"The last unlock attempt ended unclean. Starting Windows without the unlock.\r\n");
      *Skip=TRUE;return EFI_SUCCESS;
    }
  }
  if(!Table->ConIn || !Table->ConIn->ReadKeyStroke)return EFI_SUCCESS;
  if(Table->ConIn->Reset)(void)Table->ConIn->Reset(Table->ConIn,FALSE);
  Say(L"Windows GPU UNLOCK: Esc within 3 seconds for Windows only. No key needed.\r\n");
  for(UINTN i=0;i<30;i++) {
    EFI_INPUT_KEY key;EFI_STATUS s=Table->ConIn->ReadKeyStroke(Table->ConIn,&key);
    if(s==EFI_SUCCESS && (key.ScanCode==0x17 || key.UnicodeChar==27)){*Skip=TRUE;return EFI_SUCCESS;}
    if(s!=EFI_SUCCESS && s!=EFI_NOT_READY)return EFI_SUCCESS;
    (void)Table->BootServices->Stall(100000);
  }
  return EFI_SUCCESS;
#else
  if(!Table->ConIn)return EFI_UNSUPPORTED;
  EFI_STATUS s=Table->ConIn->Reset(Table->ConIn,FALSE);if(s!=EFI_SUCCESS)return s;
  Say(L"Windows GPU UNLOCK: press Esc within 5 seconds for Windows only.\r\nOtherwise the unlock application opens and still requires U once.\r\n");
  for(UINTN i=0;i<50;i++) {
    EFI_INPUT_KEY key;s=Table->ConIn->ReadKeyStroke(Table->ConIn,&key);
    if(s==EFI_SUCCESS && (key.ScanCode==0x17 || key.UnicodeChar==27)){*Skip=TRUE;return EFI_SUCCESS;}
    if(s!=EFI_SUCCESS && s!=EFI_NOT_READY)return s;
    s=Table->BootServices->Stall(100000);if(s!=EFI_SUCCESS)return s;
  }
  return EFI_SUCCESS;
#endif
}
#endif
static EFI_STATUS Unlock(VOID *Context) {
  (void)Context;
#ifdef GU_WINDOWS_IF_UNTOUCHED
  UnlockUnclean=TRUE;
  EFI_STATUS s=Table->BootServices->StartImage(UnlockImage,NULL,NULL);
  if(s==EFI_NOT_STARTED) {
    UnlockUnclean=FALSE;
    Say(L"GPU not touched. Starting Windows without the unlock.\r\n");
    return Record(NULL,"unlock-skipped-gpu-untouched",s);
  }
  if(s==EFI_SUCCESS)UnlockUnclean=FALSE;
  return s;
#else
  return Table->BootServices->StartImage(UnlockImage,NULL,NULL);
#endif
}
#endif
#ifdef GU_FULL_UNLOCK
static EFI_STATUS FullChoice(VOID *Context,BOOLEAN *Skip) {
  (void)Context;*Skip=FALSE;
  if(!Table->ConIn || !Table->ConIn->ReadKeyStroke)return EFI_UNSUPPORTED;
#ifdef GU_HEADLESS_RESEARCH
  Say(L"SINGLE RTX HEADLESS UNLOCK RESEARCH: one guarded attempt, then Windows.\r\nNo key required. Esc within 5 seconds skips all changes.\r\nScreen may stop updating. Errors stop without reset/retry; power off and F8 Windows Boot Manager.\r\n");
#elif defined(GU_AUTOMATIC_BOOT)
  Say(L"Windows GPU UNLOCK AUTO: Esc within 5 seconds boots Windows only.\r\nOtherwise one guarded unlock, then Windows. No U required.\r\nKeep AMD display/keyboard connected. Firmware mouse/cursor may pause.\r\n");
#else
  Say(L"GPU UNLOCK TEST: driver release + original IO/MEM restore.\r\nFirmware mouse/cursor may pause. AMD display/keyboard must remain connected.\r\nEsc within 5 seconds skips all changes. Otherwise press U later in the original unlock app.\r\n");
#endif
  for(UINTN i=0;i<50;i++) {
    EFI_INPUT_KEY key;EFI_STATUS s=Table->ConIn->ReadKeyStroke(Table->ConIn,&key);
    if(s==EFI_SUCCESS && (key.ScanCode==0x17 || key.UnicodeChar==27)){*Skip=TRUE;return EFI_SUCCESS;}
    if(s!=EFI_SUCCESS && s!=EFI_NOT_READY)return s;
    s=Table->BootServices->Stall(100000);if(s!=EFI_SUCCESS)return s;
  }
  /* Before any release: a GPU that is not in its power-on state (warm restart,
   * already unlocked) would only fail VerifyCold after the display is gone.
   * Skip instead, so Windows starts with nothing changed. */
  UINT32 cold[9];EFI_STATUS c=GuPeekCold(Table,cold);
  EFI_STATUS r=Record(NULL,"pre-release-cold-check",c);
  if(r==EFI_SUCCESS)r=Record(NULL,"pre-release-cold-wpr2-hi",cold[4]);
  if(r==EFI_SUCCESS)r=Record(NULL,"pre-release-cold-ss0",cold[6]);
  if(r!=EFI_SUCCESS)return r;
  if(c!=EFI_SUCCESS) {
    Say(L"GPU cold-state prerequisites could not be verified.\r\nStarting Windows without driver release or unlock. Check the pre-release log before another attempt.\r\n");
    *Skip=TRUE;
  }
  return EFI_SUCCESS;
}
static EFI_STATUS FullCapture(VOID *Context) {(void)Context;return GuCaptureGraphOnVolume(Table,Log,Root);}
static BOOLEAN ReleaseStarted;
static EFI_STATUS FullRelease(VOID *Context) {
  ReleaseStarted=TRUE;
#ifdef GU_HEADLESS_RESEARCH
  ResearchOutputDisabled=TRUE;
#endif
  (void)Context;EFI_STATUS s=GuPrepareConsole(Table,Record,NULL);
  return s==EFI_SUCCESS?GuReleaseGop(Table,Self,Record,NULL):s;
}
static EFI_STATUS FullVerifyCold(VOID *Context) {(void)Context;return GuVerifyReleased(Table,TRUE);}
static EFI_STATUS ReportVerification(EFI_STATUS s) {
  const GU_VERIFY_DIAGNOSTIC *d=GuLastVerifyDiagnostic();
  if(d->ConfigDiff) {
    ScreenStatus("PCI config mismatch byte offset",d->Offset);
    ScreenStatus("PCI config expected DWORD",d->Expected);
    ScreenStatus("PCI config observed DWORD",d->Observed);
    if(Log) {
      (void)Record(NULL,"verify-config-byte-offset",d->Offset);
      (void)Record(NULL,"verify-config-expected-dword",d->Expected);
      (void)Record(NULL,"verify-config-observed-dword",d->Observed);
    }
  }
  EFI_STATUS written=Record(NULL,d->Stage,s);
  return s==EFI_SUCCESS?written:s;
}
static EFI_STATUS FullWindows(VOID *Context) {
  (void)Context;Say(L"Unlock returned success. Checking Windows handoff, no reset.\r\n");
  EFI_STATUS s=Record(NULL,"windows-preclose-verify-begin",EFI_SUCCESS);if(s!=EFI_SUCCESS)return s;
  s=GuVerifyReleased(Table,FALSE);
  s=ReportVerification(s);if(s!=EFI_SUCCESS)return s;
  s=Record(NULL,"windows-close-files-next-then-final-verify-and-StartImage",EFI_SUCCESS);if(s!=EFI_SUCCESS)return s;
  EFI_STATUS logStatus,rootStatus;
  s=CloseBootFiles(&logStatus,&rootStatus);
  ScreenStatus("windows-close-log",logStatus);
  ScreenStatus("windows-close-root",rootStatus);if(s!=EFI_SUCCESS)return s;
  Say(L"Final fresh verification, then Windows StartImage. Failures below identify the stopping stage.\r\n");
  s=GuVerifyReleased(Table,FALSE);
  if(s!=EFI_SUCCESS){ScreenStatus("windows-final-verify",s);return ReportVerification(s);}
  /* No file/console IO between the final graph check and StartImage. */
  s=Table->BootServices->StartImage(WindowsImage,NULL,NULL);
  ScreenStatus("windows-StartImage-returned",s);return s;
}
#endif
#ifndef GU_CONSOLE_PREPARE
static EFI_STATUS Windows(VOID *Context) {
  (void)Context;
  Say(L"Starting Windows Boot Manager directly. No reset.\r\n");
#if defined(GU_WINDOWS_IF_UNTOUCHED) && !defined(GU_FULL_UNLOCK) && !defined(GU_DIAGNOSTIC_ONLY)
  (void)CloseBootFiles(NULL,NULL);
  if(!WindowsImage)return EFI_NOT_FOUND;
  WindowsTried=TRUE;
#else
  EFI_STATUS s=CloseBootFiles(NULL,NULL);if(s!=EFI_SUCCESS)return s;
#endif
  return Table->BootServices->StartImage(WindowsImage,NULL,NULL);
}
#endif
#ifdef GU_CONSOLE_PREPARE
static EFI_STATUS ReadyConsoleWindows(VOID *Context) {
  (void)Context;
  Say(L"Console test recorded. Verifying final state, then starting Windows directly.\r\n");
  return CloseBootFiles(NULL,NULL);
}
static EFI_STATUS VerifyConsole(VOID *Context) {
  (void)Context;return GuVerifyPreparedConsole(Table);
}
static EFI_STATUS StartConsoleWindows(VOID *Context) {
  (void)Context;return Table->BootServices->StartImage(WindowsImage,NULL,NULL);
}
static EFI_STATUS PrepareChoice(VOID *Context,BOOLEAN *Skip) {
  (void)Context;*Skip=FALSE;
  if(!Table->ConIn || !Table->ConIn->ReadKeyStroke)return EFI_UNSUPPORTED;
#ifdef GU_SINGLE_RTX_CONSOLE
  Say(L"R2 AUTO CONSOLE TEST: NO UNLOCK, NVIDIA GOP RETAINED.\r\nNo key required: console detach, state verification, then Windows.\r\nEsc within 5 seconds skips all changes and starts Windows.\r\nOn failure there is no reset or retry: power off, then F8 Windows Boot Manager.\r\n");
  return GuResearchChooseInput(Table,Skip);
#else
  Say(L"RTX console detach TEST. No unlock. Keep AMD display connected.\r\nPress Esc within 5 seconds to skip the test and start Windows.\r\n");
  for(UINTN i=0;i<50;i++) {
    EFI_INPUT_KEY key;EFI_STATUS s=Table->ConIn->ReadKeyStroke(Table->ConIn,&key);
    if(s==EFI_SUCCESS && (key.ScanCode==0x17 || key.UnicodeChar==27)){*Skip=TRUE;return EFI_SUCCESS;}
    if(s!=EFI_SUCCESS && s!=EFI_NOT_READY)return s;
    s=Table->BootServices->Stall(100000);if(s!=EFI_SUCCESS)return s;
  }
  return EFI_SUCCESS;
#endif
}
static EFI_STATUS CaptureConsole(VOID *Context) {
  (void)Context;return GuCaptureGraphOnVolume(Table,Log,Root);
}
static EFI_STATUS DetachConsole(VOID *Context) {
#ifdef GU_SINGLE_RTX_CONSOLE
  (void)Context;ResearchOutputDisabled=TRUE;
  EFI_STATUS s=GuPrepareConsole(Table,Record,NULL);
  return s==EFI_SUCCESS?GuResearchConfirmInput(Table,Record,NULL):s;
#else
  (void)Context;return GuPrepareConsole(Table,Record,NULL);
#endif
}
#endif
EFI_STATUS EFIAPI efi_main(EFI_HANDLE Image,EFI_SYSTEM_TABLE *St) {
  Table=St;Self=Image;
#if defined(GU_WINDOWS_IF_UNTOUCHED) && !defined(GU_FULL_UNLOCK) && !defined(GU_DIAGNOSTIC_ONLY)
  /* Nothing has run yet: hand back to the firmware BootOrder (next: Windows Boot Manager). */
  if(!St || !St->BootServices)return EFI_NOT_STARTED;
  if(St->BootServices->SetWatchdogTimer(0,0,0,NULL)!=EFI_SUCCESS)return EFI_NOT_STARTED;
  EFI_LOADED_IMAGE_PROTOCOL *loaded=NULL;
  EFI_STATUS s=St->BootServices->HandleProtocol(Image,&LoadedGuid,(VOID **)&loaded);
  if(s!=EFI_SUCCESS || !loaded)return EFI_NOT_STARTED;
#else
  if(!St || !St->BootServices)Stop();
  if(St->BootServices->SetWatchdogTimer(0,0,0,NULL)!=EFI_SUCCESS)Stop();
  EFI_LOADED_IMAGE_PROTOCOL *loaded=NULL;
  EFI_STATUS s=St->BootServices->HandleProtocol(Image,&LoadedGuid,(VOID **)&loaded);
  if(s!=EFI_SUCCESS || !loaded)Stop();
#endif
  OwnDevice=loaded->DeviceHandle;
#ifdef GU_FULL_UNLOCK
  GU_FULL_FLOW_OPS ops={NULL,Prepare,FullChoice,FullCapture,FullRelease,FullVerifyCold,Unlock,Windows,FullWindows,Record};
  s=GuFullFlow(&ops);
#elif defined(GU_CONSOLE_PREPARE)
  GU_CONSOLE_FLOW_OPS ops={NULL,Prepare,PrepareChoice,CaptureConsole,DetachConsole,ReadyConsoleWindows,VerifyConsole,StartConsoleWindows,Record};
  s=GuConsoleFlow(&ops);
#elif defined(GU_DIAGNOSTIC_ONLY)
  Say(L"GPU console diagnostic only. No unlock or driver detach. Collecting graph...\r\n");
  s=Prepare(NULL);
  if(s==EFI_SUCCESS) {
    s=GuCaptureGraphOnVolume(Table,Log,Root);
    /* Partial observations never authorize unlock. Normal Windows boot is
     * permitted because this separate image has not touched GPU state. */
    EFI_STATUS recorded=Record(NULL,"diagnostic-result",s);
    if(recorded==EFI_SUCCESS)s=Windows(NULL);
    else s=recorded;
  }
#else
  GU_HANDOFF_OPS ops={NULL,Prepare,Select,Record,Unlock,Windows};
  s=GuHandoffFlow(&ops);
#endif
#if defined(GU_WINDOWS_IF_UNTOUCHED) && !defined(GU_FULL_UNLOCK) && !defined(GU_DIAGNOSTIC_ONLY)
  /* Unattended boot. Unless the unlock image ended unclean, the GPU is either as firmware set it
   * or cleanly unlocked: start Windows if that was not tried, else return to the firmware
   * BootOrder (next: Windows Boot Manager). Only an unclean unlock still stops. */
  if(!UnlockUnclean) {
    (void)Record(NULL,"handoff-failed-windows-next",s);
    Say(L"Handoff failed with the GPU untouched or cleanly unlocked. Going on to Windows.\r\n");
    if(WindowsImage && !WindowsTried)(void)Windows(NULL);
    (void)CloseBootFiles(NULL,NULL);
    return EFI_NOT_STARTED;
  }
  /* The unlock image returned an error after touching the GPU. Windows must not start on that,
   * and nobody may be there to press the button: mark, cold reset, and the next boot starts
   * Windows only. Without the mark there is no reset, since it could repeat forever. */
  (void)Record(NULL,"handoff-unclean-cold-reset",s);
  if(St->RuntimeServices && St->RuntimeServices->SetVariable && St->RuntimeServices->ResetSystem) {
    UINT8 one=1;
    if(St->RuntimeServices->SetVariable(GU_FAILED_UNLOCK_NAME,&FailedUnlockGuid,
        EFI_VARIABLE_NON_VOLATILE|EFI_VARIABLE_BOOTSERVICE_ACCESS,1,&one)==EFI_SUCCESS) {
      Say(L"\r\nUnlock ended unclean. Cold reset in 5 seconds; the next boot starts Windows without the unlock.\r\n");
      (void)St->BootServices->Stall(5000000);
      St->RuntimeServices->ResetSystem(EfiResetCold,EFI_ABORTED,0,NULL);
    }
  }
#endif
  (void)Record(NULL,"handoff-stopped",s);
#ifdef GU_FULL_UNLOCK
  ScreenStatus("full-flow-returned",s);
#endif
#if defined(GU_FULL_UNLOCK) && defined(GU_USB_MEDIA)
  /* Default-boot USB stick: if no driver was released, the GPU and firmware are
   * untouched, so hand back to the firmware BootOrder (next: Windows Boot Manager). */
  if(!ReleaseStarted) {
    if(Log){(void)Log->Close(Log);Log=NULL;}
    if(Root){(void)Root->Close(Root);Root=NULL;}
    Say(L"Nothing was changed. Returning to the firmware boot order.\r\n");
    return s==EFI_SUCCESS || s==EFI_ABORTED?EFI_NOT_STARTED:s;
  }
#endif
#if defined(GU_DIAGNOSTIC_ONLY) && defined(GU_USB_MEDIA)
  /* Observation stick: this image never releases a driver or writes GPU state,
   * so a failed capture or Windows load hands back to the firmware BootOrder. */
  if(Log){(void)Log->Close(Log);Log=NULL;}
  if(Root){(void)Root->Close(Root);Root=NULL;}
  Say(L"Nothing was changed. Returning to the firmware boot order.\r\n");
  return s==EFI_SUCCESS || s==EFI_ABORTED?EFI_NOT_STARTED:s;
#endif
  Stop();
  return EFI_ABORTED; /* unreachable: do not fall through firmware BootOrder */
}
