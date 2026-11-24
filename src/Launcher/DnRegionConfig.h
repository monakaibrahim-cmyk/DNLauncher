#pragma once

#ifndef DN_REGION_URLS_ONLY
#include "DnLauncherDlg.h"
#endif

/**
 * @file DnRegionConfig.h
 */

#define DN_REGION_NAME                  _T("CUSTOM")
#define DN_DEFAULT_PATCH_URL            _T("http://127.0.0.1/Game/DragonNest/patch/")
#define DN_DEFAULT_PATCH_CONFIG_URL     _T("http://127.0.0.1/Game/DragonNest/patch/PatchConfigList.xml")
#ifndef DN_REGION_URLS_ONLY
typedef CDnLauncherDlg                  DnActiveLauncherDlg;
typedef IServiceModule                  DnActiveServiceModule;
#endif
