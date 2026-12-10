/*
 * Nucleo SDK - gli export: le funzioni e gli oggetti del sistema che un'app .par chiama per nome
 * (par.c li risolve al caricamento). Aggiungere qui un simbolo lo rende disponibile alle app; toglierlo
 * rompe quelle che lo usano (il loader lo dice: "NEEDS A NEWER NUCLEO").
 */
#pragma once
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *name;
    const void *addr;
} nk_export_t;

#define E(s) { #s, (const void *) &(s) }

static const nk_export_t EXPORTS[] = {
    /* memoria del processo: la zona */
    { "malloc", (const void *) nk_malloc },
    { "calloc", (const void *) nk_calloc },
    { "realloc", (const void *) nk_realloc },
    { "free", (const void *) nk_free },
    /* libc */
    E(memcpy), E(memmove), E(memset), E(memcmp), E(memchr),
    E(strlen), E(strcmp), E(strncmp), E(strcpy), E(strncpy), E(strcat), E(strncat), E(strchr), E(strrchr),
    E(strstr), E(strcasecmp), E(strncasecmp), E(strspn), E(strcspn), E(strtok_r),
    E(snprintf), E(vsnprintf), E(sprintf), E(sscanf),
    E(atoi), E(atol), E(strtol), E(strtoul), E(strtof), E(strtod), E(abs), E(labs), E(qsort), E(bsearch),
    E(abort), E(rand), E(srand),
    E(time), E(localtime_r), E(gmtime_r), E(strftime), E(mktime),
    /* matematica */
    E(sinf), E(cosf), E(tanf), E(asinf), E(acosf), E(atanf), E(atan2f), E(sqrtf), E(expf), E(logf), E(log10f),
    E(powf), E(floorf), E(ceilf), E(fabsf), E(fmodf), E(roundf), E(lroundf), E(fminf), E(fmaxf), E(hypotf),
    E(sin), E(cos), E(sqrt), E(pow), E(floor), E(ceil), E(fabs), E(fmod), E(exp), E(log), E(atan2), E(round),
    /* file (la scheda e' in /sd) */
    E(open), E(close), E(read), E(write), E(lseek), E(stat), E(fstat), E(unlink), E(rename), E(mkdir), E(rmdir),
    E(opendir), E(readdir), E(closedir), E(fsync),
    /* NucleoFoundation */
    E(kNFObject), E(NFAlloc), E(NFRetain), E(NFRelease), E(NFIsKindOf), E(NFClassName),
    E(NFMainThread), E(NFUtilityThread), E(NFBackgroundThread),
    E(NFNotificationObserve), E(NFNotificationRemove), E(NFNotificationPost),
    E(NFFileExists), E(NFFileGetInfo), E(NFFileListDirectory), E(NFFileMakeDirectory), E(NFFileRemove),
    E(NFFileMove), E(NFFileCopy), E(NFPathName), E(NFPathExtension),
    E(NFDataCreate), E(NFDataCreateWithContentsOfFile), E(NFDataLength), E(NFDataSetLength), E(NFDataBytes),
    E(NFDataWriteToFile),
    E(NFDefaultsInt), E(NFDefaultsSetInt), E(NFDefaultsString), E(NFDefaultsSetString), E(NFDefaultsSetProtection),
    E(NFLibraryAvailable), E(NFLibraryWrite), E(NFLibraryAppend), E(NFLibraryRead), E(NFLibrarySize), E(NFLibraryRemove),
    E(NFKeychainGet), E(NFKeychainSet),
    E(NFHTTPRequestCreate), E(NFHTTPRequestSetHeader), E(NFHTTPRequestSetBody), E(NFHTTPRequestSetBodyLength),
    E(NFHTTPRequestStart), E(NFHTTPRequestCancel), E(NFHTTPRequestStatus), E(NFNetworkUse), E(NFNetworkConnected),
    E(NFNetworkSetDelegate), E(NFNetworkGetState),
    E(NFWebFormPresent), E(NFWebFormAddress), E(NFWebFormDismiss), E(NFTextToASCII),
    E(NFScriptGuide), E(NFScriptInstall),
    E(NFTimeMicros), E(NFLog), E(NFMemoryAvailable),
    /* NucleoUI */
    E(NUIColorAccent), E(NUITextWidth), E(NUIScreenWidth), E(NUIScreenHeight), E(NUISpringStep),
    E(NUIFillRect), E(NUIFillCircle), E(NUIDrawText), E(NUIDrawIcon), E(NUIPushClip), E(NUIPopClip), E(NUIDrawPixels),
    E(kNUIView), E(NUIViewAlloc), E(NUIViewCreate), E(NUIViewAddSubview), E(NUIViewRemoveFromSuperview),
    E(NUIViewSetFrame), E(NUIViewSetNeedsLayout), E(NUIViewScreenRect), E(NUIViewDraw), E(NUIViewTouch),
    E(kNUILabel), E(NUILabelCreate), E(NUILabelSetText),
    E(kNUIButton), E(NUIButtonCreate), E(NUIButtonSetTitle),
    E(kNUIImageView), E(NUIImageViewCreate), E(NUIImageViewSetImage),
    E(NUIImageCreateFromJPEG), E(NUIImageJPEGSize), E(NUIImageWidth), E(NUIImageHeight),
    E(kNUIScrollView), E(NUIScrollViewCreate), E(NUIScrollViewScrollTo),
    E(kNUITableView), E(NUITableViewCreate), E(NUITableViewReloadData),
    E(kNUITextView), E(NUITextViewCreate), E(NUITextViewSetText), E(NUITextViewAppend), E(NUITextViewLoadFile), E(NUITextViewSaveFile),
    E(NUITextViewSetEditing),
    E(NUIAlertPresent), E(NUIContextMenuPresent), E(NUIPromptPresent), E(NUIOverlayVisible),
    E(kNUIViewController), E(NUIViewControllerAlloc), E(NUIViewControllerView), E(NUIViewControllerSetTitle),
    E(NUIViewControllerSetRightItem),
    E(kNUINavigationController), E(NUINavigationControllerCreate), E(NUINavigationPush), E(NUINavigationPop),
    E(NUINavigationSetBarHidden),
    E(NUIApplicationMain), E(NUIApplicationSetRootViewController), E(NUIApplicationSetFullscreen),
    E(NUIApplicationQuit), E(NUIApplicationBundlePath),
    /* NucleoMedia */
    E(NMMovieOpen), E(NMMovieDuration), E(NMMovieFrameRate), E(NMMovieWidth), E(NMMovieHeight),
    E(NMMovieFrameCount), E(NMMovieHasAudio),
    E(kNMPlayerView), E(NMPlayerViewCreate), E(NMPlayerViewSetMovie), E(NMPlayerViewPlay), E(NMPlayerViewPause),
    E(NMPlayerViewIsPlaying), E(NMPlayerViewSeek), E(NMPlayerViewPosition),
};

#undef E
