// Included by settings_ui.cpp in its anonymous namespace. Command numbers
// map directly to this table, even after results are ranked.
struct SettingDestination {
    I title;
    int page;
    unsigned expanded;
    I description{};
    I section{};
    std::wstring_view aliases{}; // Search input only. Display text comes from the catalog.
};

constexpr SettingDestination destinations[] = {
    // Appearance
    {I::SettingsTheme, 0, 0, I::SettingsThemeDesc, I::SettingsSecThemeColor,
        L"夜间模式|黑暗模式|亮色|暗色|深色模式|浅色模式|dark mode|light mode|dark theme"},
    {I::SettingsThemePack, 0, 0, I::SettingsThemePackDesc, I::SettingsSecThemeColor,
        L"更换主题包|下载主题|主题商店|theme store"},
    {I::SettingsIconTheme, 0, 0, I::SettingsIconThemeDesc, I::SettingsSecThemeColor,
        L"图标包|icon pack"},
    {I::SettingsThemeColor, 0, 0, I::SettingsThemeColorDesc, I::SettingsSecThemeColor,
        L"强调色|配色|主题颜色|accent|accent color"},
    {I::AccentCustomTitle, 0, 32, I::AccentCustomDesc, I::SettingsSecThemeColor,
        L"自定义主题色|颜色选择器|color picker"},
    {I::SettingsWindowEffect, 0, 0, I::SettingsWindowEffectDesc, I::SettingsSecThemeColor,
        L"透明|毛玻璃|液态玻璃|模糊|窗口材质|mica|glass|acrylic|blur"},
    {I::SettingsFrameLook, 0, 0, I::SettingsFrameLookDesc, I::SettingsSecThemeColor,
        L"透明度|边框|窗口外观|opacity"},
    {I::MenuAcrylic, 0, 0, I::MenuAcrylicDesc, I::SettingsSecThemeColor,
        L"菜单透明|右键毛玻璃|菜单模糊"},
    {I::SettingsWallpaper, 0, 0, I::SettingsWallpaperDesc, I::SettingsSecBackground,
        L"背景图片|背景图|桌面壁纸|background image"},
    {I::SettingsWallpaperLook, 0, 0, I::SettingsWallpaperLookDesc, I::SettingsSecBackground},
    {I::SettingsWallpaperBlur, 0, 0, I::SettingsWallpaperBlurDesc, I::SettingsSecBackground,
        L"壁纸模糊度|背景模糊|background blur"},
    {I::SettingsLanguage, 0, 0, I::SettingsLanguageDesc, I::SettingsSecTextLanguage,
        L"切换语言|简体|繁体|英文|英语|english|chinese"},
    {I::SettingsTextRender, 0, 0, I::SettingsTextRenderDesc, I::SettingsSecTextLanguage,
        L"清晰度|字体|模糊|抗锯齿|cleartype|font rendering"},
    {I::SettingsUiFontSize, 0, 0, I::SettingsUiFontSizeDesc, I::SettingsSecTextLanguage,
        L"字体|文字大小|字号|缩放|font|text size|scaling"},
    // Extensions and layout
    {I::NativeExtensionSettingsTitle, ui::kSettingsPageNativeExtensions, 0, I::NativeExtensionSettingsIntro, I::PreviewPacks,
        L"扩展设置|插件管理|插件选项|extension settings"},
    {I::SettingsPageUiLayout, ui::kSettingsPageUiLayout, 0, {}, {},
        L"精简界面|自定义布局|界面设置|ui layout"},
    {I::UilSecStart, ui::kSettingsPageUiLayout, 0, I::SecDescUilStart, {},
        L"界面模式|专注|标准模式|工作台|layout preset"},
    {I::LayoutRowSidebar, ui::kSettingsPageUiLayout, 0, I::UilSidebarDesc, I::UilSecWindow,
        L"显示侧边栏|左边栏|导航栏|侧栏|sidebar|navigation pane"},
    {I::LayoutTglTabs, ui::kSettingsPageUiLayout, 0, I::UilTabsDesc, I::UilSecWindow,
        L"显示标签栏|标签页栏|tab bar"},
    {I::LayoutRowAddress, ui::kSettingsPageUiLayout, 0, I::UilAddressDesc, I::UilSecWindow,
        L"地址栏样式|面包屑|完整路径|路径栏|breadcrumb|path bar"},
    {I::UilAddressSeparator, ui::kSettingsPageUiLayout, 0, I::UilAddressSeparatorDesc, I::UilSecWindow,
        L"地址栏分隔符|分隔符|箭头|正斜杠|反斜杠|address separator|slash|backslash"},
    {I::UilCopySeparator, ui::kSettingsPageUiLayout, 0, I::UilCopySeparatorDesc, I::UilSecWindow,
        L"复制路径分隔符|复制路径|正斜杠|双反斜杠|copy path separator|slash|escaped backslash"},
    {I::LayoutRowCommands, ui::kSettingsPageUiLayout, 0, I::UilCommandsDesc, I::UilSecWindow,
        L"显示工具栏|按钮|工具栏|toolbar|command bar"},
    {I::UilToolbarLabels, ui::kSettingsPageUiLayout, 0, I::UilToolbarLabelsDesc, I::UilSecWindow,
        L"工具栏按钮文字|纯图标|按钮标签|toolbar labels|icons only"},
    {I::LayoutTglStatus, ui::kSettingsPageUiLayout, 0, I::UilStatusDesc, I::UilSecWindow,
        L"显示状态栏|底部信息|状态条|status bar"},
    {I::UilView, ui::kSettingsPageUiLayout, 0, I::UilViewDesc, I::UilSecList,
        L"默认布局|图标视图|详细信息视图"},
    {I::UilSecTitle, ui::kSettingsPageUiLayout, 0, I::SecDescUilTitle, {},
        L"自定义标题栏|标题按钮|title bar"},
    {I::UilSizeSidebar, ui::kSettingsPageUiLayout, 0, I::UilSizeSidebarDesc, I::UilSecSize},
    {I::UilSizeSearch, ui::kSettingsPageUiLayout, 0, I::UilSizeSearchDesc, I::UilSecSize},
    // File list
    {I::SettingsDoubleClickInterval, 9, 0, I::SettingsDoubleClickIntervalDesc, I::SettingsSecOpenSelect,
        L"双击速度|双击时间|double click speed"},
    {I::SettingsClickOpen, 9, 0, I::SettingsClickOpenDesc, I::SettingsSecOpenSelect,
        L"单击打开|单点打开|鼠标|一键打开|双击文件|双击打开|single click|double click|click"},
    {I::SettingsItemCheckboxes, 9, 0, I::SettingsItemCheckboxesDesc, I::SettingsSecOpenSelect,
        L"勾选框|勾选|多选|打勾|多选框|checkbox|select items"},
    {I::SettingsBlankClickBack, 9, 0, I::SettingsBlankClickBackDesc, I::SettingsSecOpenSelect,
        L"空白返回|双击返回|返回上层|空白处返回|double click background"},
    {I::SettingsShowHidden, 9, 0, I::SettingsShowHiddenDesc, I::SettingsSecVisibleItems,
        L"查看隐藏文件|隐藏文件夹|看不到文件|隐藏项|显示隐藏项|hidden|show hidden|hidden files"},
    {I::SettingsShowProtected, 9, 0, I::SettingsShowProtectedDesc, I::SettingsSecVisibleItems,
        L"系统隐藏文件|操作系统文件|显示系统文件|protected files|system files"},
    {I::SettingsFolderSort, 9, 0, I::SettingsFolderSortDesc, I::SettingsSecVisibleItems,
        L"目录置顶|文件夹排前面|文件夹优先|混合排序|folders first"},
    {I::SettingsRowHeight, 9, 0, I::SettingsRowHeightDesc, I::SettingsSecListLook,
        L"行间距|密度|间距|紧凑模式|文件列表行高|density|row spacing"},
    {I::ListZebraRows, 9, 0, I::ListZebraRowsDesc, I::SettingsSecListLook,
        L"斑马纹|隔行变色|交替行底色|zebra|striped rows"},
    {I::ListSmartDate, 9, 0, I::ListSmartDateDesc, I::SettingsSecListLook,
        L"时间格式|修改时间|昨天|relative dates"},
    {I::ListSizeBar, 9, 0, I::ListSizeBarDesc, I::SettingsSecListLook},
    {I::ListTagNameColor, 9, 0, I::ListTagNameColorDesc, I::SettingsSecListLook},
    {I::ListSelectionOutline, 9, 0, I::ListSelectionOutlineDesc, I::SettingsSecListLook},
    {I::ListThumbnailBadges, 9, 0, I::ListThumbnailBadgesDesc, I::SettingsSecListLook,
        L"缩略图|角标|应用图标|thumbnail badge"},
    {I::MediaColumnsTitle, 9, 0, I::MediaColumnsDesc, I::SettingsSecListLook,
        L"媒体列|表头|专用列|media columns"},
    {I::FolderCardStyle, 9, 0, I::FolderCardStyleDesc, I::SettingsSecListLook},
    {I::FolderCardLook, 9, 0, I::FolderCardLookDesc, I::SettingsSecListLook,
        L"卡片配色|文件夹颜色|folder color"},
    {I::FolderCardPhotos, 9, 0, I::FolderCardPhotosDesc, I::SettingsSecListLook},
    {I::FolderCardGlass, 9, 0, I::FolderCardGlassDesc, I::SettingsSecListLook},
    {I::FolderCardTags, 9, 0, I::FolderCardTagsDesc, I::SettingsSecListLook},
    {I::FolderCardFan, 9, 0, I::FolderCardFanDesc, I::SettingsSecListLook},
    {I::ThumbCache, 9, 0, I::ThumbCacheDesc, I::SettingsSecListLook,
        L"缩略图缓存|thumbnail cache"},
    {I::AliasMark, 9, 0, I::AliasMarkDesc, I::SettingsSecListLook},
    {I::SettingsTreeSticky, 9, 0, I::SettingsTreeStickyDesc, I::SettingsSecListLook},
    {I::SettingsScrollPastEnd, 9, 0, I::SettingsScrollPastEndDesc, I::SettingsSecListLook},
    {I::ListMtimeHint, 9, 0, I::ListMtimeHintDesc},
    {I::ListMtimeRange, 9, 0, I::ListMtimeRangeDesc, I::ListMtimeHint},
    {I::ListMtimePalette, 9, 0, I::ListMtimePaletteDesc, I::ListMtimeHint},
    {I::SyncOneDrive, 9, 0, I::SyncOneDriveDesc, I::SettingsSecSyncStatus},
    {I::SyncSvn, 9, 0, I::SyncSvnDesc, I::SettingsSecSyncStatus},
    // Tabs and windows
    {I::SettingsOpenPulseIcon, 10, 0, I::SettingsOpenPulseIconDesc, I::SettingsSecOpenWindows,
        L"多开|多窗口|多实例|重复启动|multiwindow|multiple windows|multiple instances"},
    {I::SettingsNewWindowShows, 10, 0, I::SettingsNewWindowShowsDesc, I::SettingsSecOpenWindows,
        L"多开|多窗口|multiwindow"},
    {I::SettingsArrangeMinimized, 10, 0, I::SettingsArrangeMinimizedDesc, I::SettingsSecArrangeWindows,
        L"包含最小化窗口|最小化排列|include minimized"},
    {I::SettingsArrangeGap, 10, 0, I::SettingsArrangeGapDesc, I::SettingsSecArrangeWindows,
        L"窗口缝隙|窗口距离|窗口排列间距|视窗间距|視窗間距|window spacing|window gap|gap between windows"},
    {I::SettingsTabActiveStyle, 10, 0, I::SettingsTabActiveStyleDesc, I::SettingsSecTabs,
        L"渐变|托起|active tab style|gradient"},
    {I::SettingsTabLayout, 10, 0, I::SettingsTabLayoutDesc, I::SettingsSecTabs,
        L"多排|多行|换行|两排|多排标签|多行标签|标签页换行|标签换行|两排标签|标签页布局|多排分頁|多行分頁|多排標籤|multi row|multi row tab|"
        L"multi row tabs|wrap|wrap tabs|duopaibiaoqian|dpbq"},
    {I::SettingsTabRows, 10, 0, I::SettingsTabRowsDesc, I::SettingsSecTabs,
        L"多排|多行|标签行数|多排上限|分頁列數|rows|max rows"},
    {I::SettingsHomeFolder, 10, 0, {}, I::SettingsSecOpenLocation,
        L"主页|默认目录|起始位置|home folder"},
    {I::SettingsStartupOpen, 10, 0, I::SettingsStartupOpenDesc, I::SettingsSecOpenLocation,
        L"恢复上次窗口|记住上次打开|启动位置|崩溃恢复|会话恢复|restore session|restore tabs"},
    {I::SettingsNewTabOpen, 10, 0, I::SettingsNewTabOpenDesc, I::SettingsSecOpenLocation,
        L"新标签页位置|默认目录|新标签打开|new tab location"},
    {I::SettingsExternalOpen, 10, 0, I::SettingsExternalOpenDesc, I::SettingsSecOpenWindows,
        L"不想打开新窗口|外部打开|多开文件夹|同一窗口|external folder|same window"},
    {I::SettingsVerticalTabs, 10, 0, I::SettingsVerticalTabsDesc, I::SettingsSecTabs,
        L"竖排标签|垂直标签|纵向标签|侧边标签|竖向标签|垂直分頁|直式分頁|豎排標籤|直式標籤|vertical tabs|side tabs|"
        L"shupaibiaoqian|spbq"},
    {I::PinnedNames, 10, 0, I::PinnedNamesDesc, I::SettingsSecTabs},
    {I::SettingsCloseTabDoubleClick, 10, 0, I::SettingsCloseTabDoubleClickDesc, I::SettingsSecTabs,
        L"双击关闭|标签栏|double click to close"},
    {I::SettingsSidebarNewTab, 10, 0, I::SettingsSidebarNewTabDesc, I::SettingsSecTabs},
    {I::SettingsCloseLastTab, 10, 0, I::SettingsCloseLastTabDesc, I::SettingsSecTabs,
        L"最后标签|退出窗口|close last tab"},
    {I::SettingsDimInactivePanes, 10, 0, I::SettingsDimInactivePanesDesc, I::SettingsSecTabs},
    // Startup and integration
    {I::StartupDialogsTitle, 11, 0, I::StartupDialogsDesc, {},
        L"打开与保存|保存窗口|文件对话框|文件选择器|接管另存为|替换打开窗口|另存为|保存对话框|file picker|file dialog|save as|"
        L"open dialog"},
    {I::SettingsIntegration, 11, 0, I::SecDescIntegration, {},
        L"替代资源管理器|资源管理器接管|接管文件夹|默认打开文件夹|replace explorer|default file manager"},
    {I::SettingsDefaultManager, 11, 0, I::SettingsDefaultManagerDesc, I::SettingsIntegration},
    {I::SettingsOpenFolders, 11, 0, I::SettingsOpenFoldersDesc, I::SettingsIntegration},
    {I::SettingsWinE, 11, 0, I::SettingsWinEDesc, I::SettingsIntegration,
        L"win e|接管快捷键|资源管理器快捷键|windows e"},
    {I::SettingsThisPc, 11, 0, I::SettingsThisPcDesc, I::SettingsIntegration,
        L"我的电脑|我的電腦|my computer"},
    {I::SettingsRecycleBin, 11, 0, I::SettingsRecycleBinDesc, I::SettingsIntegration,
        L"回收站|资源回收筒|recycle bin"},
    {I::SettingsExplorerWindows, 11, 0, I::SettingsExplorerWindowsDesc, I::SettingsIntegration},
    {I::SettingsLaunch, 11, 0, I::SettingsLaunchDesc, I::SettingsSecStartupTray,
        L"开机启动|开机自动启动|自动启动|启动项|登录自启|开机运行|开机自动打开|開機啟動|開機自動啟動|start with windows|run at startup|"
        L"launch at startup|startup|auto start|auto launch|kaijiziqi|kjzq|kaijiqidong|kjqd"},
    {I::SettingsStartInTray, 11, 0, I::SettingsStartInTrayDesc, I::SettingsSecStartupTray,
        L"开机静默启动|最小化启动|不显示窗口|开机隐藏|start minimized|silent startup|start in tray"},
    {I::SettingsKeepRunning, 11, 0, I::SettingsKeepRunningDesc, I::SettingsSecStartupTray,
        L"关闭到托盘|最小化到托盘|关闭不退出|关掉还在后台|点叉退出|关闭后退出|常驻后台|后台运行|退出程序|關閉到托盤|關閉到系統匣|最小化到系統匣|縮小到系統匣|"
        L"close to tray|close to system tray|minimize to tray|run in background|tuopan|"
        L"guanbidaotuopan|gbdtp"},
    {I::SettingsNotifyIcon, 11, 0, I::SettingsNotifyIconDesc, I::SettingsSecStartupTray,
        L"系统托盘|通知区域|右下角图标|托盘图标|system tray|tray icon|tuopan"},
    {I::SettingsShellTags, 11, 0, I::SettingsShellTagsDesc, I::SettingsSecExplorer,
        L"右键标签|资源管理器标签"},
    // File operations
    {I::SettingsConfirmDelete, 12, 0, I::SettingsConfirmDeleteDesc, I::SettingsSecDelete,
        L"删除确认|删除提示|二次确认|防误删|不要询问|删除弹窗|刪除確認|刪除提示|delete confirmation|confirm delete|"
        L"confirm deletion|shanchuqueren|scqr"},
    {I::SettingsShelfShake, 12, 0, I::SettingsShelfShakeDesc, I::SettingsSecStaging,
        L"摇一摇|晃一晃|浮动架|拖放|dropshelf|shake"},
    {I::SettingsShelfSensitivity, 12, 0, I::SettingsShelfSensitivityDesc, I::SettingsSecStaging},
    {I::SettingsShelfPosition, 12, 0, I::SettingsShelfPositionDesc, I::SettingsSecStaging},
    {I::SettingsShelfAutoHide, 12, 0, I::SettingsShelfAutoHideDesc, I::SettingsSecStaging,
        L"暂存区自动隐藏|自动隐藏暂存区|auto hide shelf"},
    {I::SettingsTrayIcon, 12, 0, I::SettingsTrayIconDesc, I::SettingsSecStaging,
        L"暂存|文件图标大小|staging icon size"},
    {I::TrayHideWhenEmpty, 12, 0, I::TrayHideWhenEmptyDesc, I::SettingsSecStaging},
    {I::SettingsLanDiscovery, 12, 0, I::SettingsLanDiscoveryDesc, I::SidebarNetworkLocations,
        L"局域网|网络发现|network discovery"},
    {I::SettingsLanCache, 12, 0, I::SettingsLanCacheDesc, I::SidebarNetworkLocations},
    {I::SettingsNetworkRecent, 12, 0, I::SettingsNetworkRecentDesc, I::SidebarNetworkLocations,
        L"最近网络|网络历史|局域网|network history"},
    {I::SettingsRecentItems, 12, 0, I::SettingsRecentItemsDesc, {},
        L"最近文件|最近打开|历史记录|不留痕迹|清除记录|隐私|最近檔案|最近使用的檔案|最近開啟|recent files|recent items|history|"
        L"privacy|zuijinwenjian|zjwj"},
    {I::NetworkShowHiddenShares, 12, 0, {}, I::SidebarNetworkLocations},
    {I::SettingsClearNetwork, 12, 0, I::SettingsClearNetworkDesc, I::SidebarNetworkLocations,
        L"清除网络记录|清理网络缓存|clear network history"},
    {I::SettingsChangeTracking, 12, 0, I::SettingsChangeTrackingDesc, I::SettingsSecChanges},
    // Search and dialogs
    {I::GlobalSearch, 1, 0, I::GlobalSearchDesc, {},
        L"快速搜索|全局查找|呼出搜索|搜索栏|global search"},
    {I::GlobalSearchHotkey, 1, 0, I::GlobalSearchHotkeyDesc, I::GlobalSearch,
        L"热键|呼出搜索|快捷键|alt space|ctrl space|search hotkey"},
    {I::GlobalSearchDoubleCtrl, 1, 0, I::GlobalSearchDoubleCtrlDesc, I::GlobalSearch,
        L"双击ctrl|双按ctrl|双ctrl|连按ctrl|ctrlctrl|ctrl误触|按ctrl弹出搜索|全局搜索快捷键|双击控制键|快捷搜索|按兩下ctrl|"
        L"雙擊ctrl|連按ctrl|double ctrl|double tap ctrl|ctrl twice|double control|shuangjictrl|"
        L"sjctrl"},
    {I::GlobalSearchDoubleCtrlGap, 1, 0, I::GlobalSearchDoubleCtrlGapDesc, I::GlobalSearch,
        L"双击速度|ctrl间隔|连按速度|ctrl delay|ctrl interval"},
    {I::GlobalSearchApps, 1, 0, I::GlobalSearchAppsDesc, I::GlobalSearch,
        L"搜索应用|搜索程序|app search"},
    {I::GlobalSearchAppsFirst, 1, 0, I::GlobalSearchAppsFirstDesc, I::GlobalSearch},
    {I::DialogJumpBar, 11, 0, I::DialogJumpBarDesc, I::StartupDialogsTitle,
        L"保存快捷栏|ctrl g|快捷跳转|路径栏|dialog bar"},
    {I::DialogJumpAuto, 11, 0, I::DialogJumpAutoDesc, I::StartupDialogsTitle,
        L"保存自动跳转|路径自动跳转|保存路径|跟随当前目录|自动跳目录|另存为|dialog jump"},
    {I::SearchPinyin, 1, 0, I::SearchPinyinDesc, {},
        L"拼音检索|拼音首字母|全拼|pinyin|pyss"},
    {I::JumpHistory, 1, 0, I::JumpHistoryDesc, {},
        L"访问记录|常用文件夹|最近目录|跳转记录|常去的位置|frequent folders"},
    {I::ContentIndexManage, 1, 0, {}, {},
        L"文件内容搜索|全文搜索|搜正文|内容索引|full text search|content search"},
    {I::IndexLocation, 1, 2, {}, {},
        L"索引范围|搜索范围|索引目录|搜索目录|磁盘|index path|search scope"},
    {I::LocalDrives, 1, 2, {}, {},
        L"本地驱动器|索引磁盘|drive selection"},
    {I::Exclusions, 1, 2, {}, {},
        L"排除目录|排除路径|排除文件夹|exclude folders"},
    {I::ServerFolders, 1, 2, {}, {},
        L"共享目录|网络索引|服务器索引|network index"},
    // Menus, maintenance and preview
    {I::SettingsContextMenu, 2, 0, {}, {},
        L"右键菜单|系统右键菜单|context menu|right click menu"},
    {I::SettingsContextLargeIcons, 2, 0, I::SettingsContextLargeIconsDesc, I::SettingsContextMenu,
        L"右键图标|菜单大小|右键菜单大图标|menu icons"},
    {I::SettingsOpenWithMru, 2, 0, I::SettingsOpenWithMruDesc, I::SettingsContextMenu,
        L"打开方式|右键应用|菜单打开|open with"},
    {I::SettingsDuplicates, 4, 0, {}, {},
        L"查重|去重|重复项|duplicate finder"},
    {I::QuickPreview, 5, 4, I::HoverOverOrPressSpaceToPreviewFilesChooseHowExploreFormatSup, {},
        L"快速查看|预览文件|quicklook|quick preview"},
    {I::PreviewPacks, 8, 0, I::PacksPageIntro, {},
        L"预览增强包|预览插件|图片预览|格式支持|预览格式|raw|preview packs|preview plugins"},
    {I::DownloadSourceTitle, 8, 0, I::DownloadSourceDesc, I::PreviewPacks},
    {I::SettingsAboutDiagnostics, 3, 0, {}, {},
        L"关于pulse|版本信息|诊断日志|about pulse"},
    {I::SettingsShowPerformance, 3, 0, I::SettingsShowPerformanceDesc},
    {I::SettingsHints, 3, 0, I::SettingsHintsDesc, I::SettingsSecTips},
    {I::SettingsHintsReset, 3, 0, I::SettingsHintsResetDesc, I::SettingsSecTips},
    {I::SettingsTransfer, 3, 0, I::SettingsTransferDesc, {},
        L"导入设置|导出设置|备份设置|import settings|export settings|backup"},
    {I::SettingsAutoUpdate, 3, 0, I::SettingsAutoUpdateDesc, {},
        L"自动更新|检查更新|check updates"},
    // Additional action settings and page links
    {I::SettingsNameHighlight, 9, 0, I::SettingsNameHighlightDesc, I::SettingsSecOpenSelect,
        L"名称底衬|文件名底色|名称高亮|name highlight"},
    {I::SettingsHoverSelect, 9, 0, I::SettingsHoverSelectDesc, I::SettingsSecOpenSelect,
        L"悬停选择|鼠标经过|自动选中|指向选择|移上去|懸停選中|懸停選取|停留選取|hover|hover select|select on hover|"
        L"xuantingxuanzhong|xtxz"},
    {I::ListMtimeFade, 9, 0, I::ListMtimeFadeDesc, I::ListMtimeHint},
    {I::ListMtimeBold, 9, 0, I::ListMtimeBoldDesc, I::ListMtimeHint},
    {I::ListMtimeTree, 9, 0, I::ListMtimeTreeDesc, I::ListMtimeHint},
    {I::ListMtimeOtherViews, 9, 0, I::ListMtimeOtherViewsDesc, I::ListMtimeHint},
    {I::ListMtimeFlash, 9, 0, I::ListMtimeFlashDesc, I::ListMtimeHint},
    {I::IntegrationMaster, 11, 0, I::IntegrationMasterDesc, I::SettingsIntegration,
        L"用pulse打开文件夹|默认用pulse打开|接管文件夹|open folders with pulse"},
    {I::SettingsChangeDays, 12, 0, I::SettingsChangeDaysDesc, I::SettingsSecChanges,
        L"最近变化范围|变化天数|change history"},
    {I::KeyboardShortcuts, 7, 0, I::ClickAnyKeyToChangeItItWorksAtOnceShortcutHelpAndButtonTipsS, {},
        L"热键|键盘快捷键|快速鍵|快捷鍵|hotkeys|key bindings|shortcuts"},
    {I::AsstPageTitle, ui::kSettingsPageAssistant, 0, I::AsstPageIntro, {},
        L"人工智能|对话|智能助手|ai助理|ai助手|ctrl j|assistant|chat"},
    {I::SearchSwitch, 1, 0, I::SearchSwitchDesc, {},
        L"索引服务|启用索引|index service"},
    {I::ReleaseNotes, 3, 0, I::ReleaseNotesDesc, {},
        L"更新日志|版本记录|changelog"},
    {I::AiPackTitle, ui::kSettingsPageAi, 0, I::AiPageIntro, {},
        L"mcp服务|ai增强包|claude|mcp"},
    {I::StoreTitle, 8, 0, I::StoreIntro, {},
        L"扩展管理|插件商店|扩展与增强|extension store|plugins"},
    {I::DialogAdaptiveLegacy, 11, 0, I::DialogAdaptiveLegacyDesc, I::StartupDialogsTitle,
        L"兼容对话框|传统对话框|legacy dialogs"},
    {I::PreviewTrigger, 5, 4, I::HoverOverOrPressSpaceToPreviewFilesChooseHowExploreFormatSup, {},
        L"空格预览|按空格预览|空格键|空格快速预览|按空格键预览|悬停预览|预览组件|预览处理器|空格預覽|空白鍵預覽|space|space preview|"
        L"spacebar preview|hover preview|konggeyulan|kgyl"},
    {I::HoverDelay, 5, 4, I::HowLongThePointerRestsBeforeTheCardAppears, I::PreviewTrigger,
        L"悬停时间|hover time"},
    {I::CardSize, 5, 4, I::FollowsTheContentSShapeHoldCtrlToEnlarge, I::PreviewTrigger,
        L"悬停卡片大小|预览卡片尺寸|preview card size"},
    {I::HoldPreviewTitle, 5, 4, I::HoldPreviewDesc, I::PreviewTrigger},
    {I::PreviewSizeTitle, 5, 4, I::PreviewSizeDesc, I::PreviewWindowSection,
        L"预览窗口大小|preview window size"},
    {I::PreviewRememberSize, 5, 4, I::PreviewRememberDesc, I::PreviewWindowSection},
    {I::PreviewSpaceTitle, 5, 4, I::PreviewSpaceDesc, I::PreviewWindowSection,
        L"视频空格键|空格暂停|space to pause"},
    {I::PreviewLoopTitle, 5, 4, I::PreviewLoopDesc, I::PreviewWindowSection,
        L"循环视频|动图循环|loop video"},
};

std::wstring SettingDescription(I title) {
    for (const auto& entry : destinations) {
        if (entry.title == title) return l10n::Get(entry.description);
    }
    return {};
}

I SettingPageLabel(int page) {
    switch (page) {
    case 0: return I::SettingsAppearance;
    case 1: return I::SettingsSearchIndex;
    case 2:
    case 6: return I::ContextMenu;
    case 3: return I::SettingsAboutDiagnostics;
    case 4: return I::SettingsDuplicates;
    case 5: return I::QuickPreview;
    case 7: return I::KeyboardShortcuts;
    case 8: return I::StoreTitle;
    case 9: return I::SettingsFileList;
    case 10: return I::SettingsPageTabs;
    case 11: return I::SettingsPageSystem;
    case 12: return I::SettingsPageFileOps;
    case ui::kSettingsPageAi: return I::AiPackTitle;
    case ui::kSettingsPageAssistant: return I::AsstPageTitle;
    case ui::kSettingsPageNativeExtensions: return I::NativeExtensionSettingsTitle;
    case ui::kSettingsPageUiLayout: return I::SettingsPageUiLayout;
    default: return {};
    }
}

std::wstring DestinationCategory(int page) {
    return l10n::Get(SettingPageLabel(page));
}

namespace settings_search {

using Words = std::vector<std::wstring>;

// Spaces between words are optional, including between a Chinese verb and a key name.
std::wstring Normalize(std::wstring_view text, Words* words = nullptr) {
    std::wstring result;
    result.reserve(text.size());
    size_t start = 0;
    for (wchar_t c : text) {
        if (c >= 0xff01 && c <= 0xff5e) c = static_cast<wchar_t>(c - 0xfee0); // Full-width ASCII.
        if (c <= L' ' || (c < 128 && iswpunct(c)) || c == 0xa0 || c == 0xb7 ||
            (c >= 0x2000 && c <= 0x206f) || (c >= 0x3000 && c <= 0x303f)) {
            // Only whitespace separates required words. Punctuation inside a
            // shortcut or a hyphenated term must not create unrelated matches.
            if (iswspace(c) || c == 0xa0 || c == 0x3000) {
                if (words && result.size() > start) words->push_back(result.substr(start));
                start = result.size();
            }
        } else {
            result.push_back(static_cast<wchar_t>(towlower(c)));
        }
    }
    if (words && result.size() > start) words->push_back(result.substr(start));
    return result;
}

void Add(Words& words, std::wstring_view text) {
    auto key = Normalize(text);
    if (!key.empty() && std::find(words.begin(), words.end(), key) == words.end())
        words.push_back(std::move(key));
}

void AddTranslations(Words& words, I id) {
    if (id == I{}) return;
    for (auto language : {l10n::Language::ZhCN, l10n::Language::ZhTW, l10n::Language::EnUS})
        Add(words, l10n::GetForLanguage(id, language));
}

struct Entry {
    Words labels, aliases, details, sections, pages;
};

std::vector<Entry> BuildIndex() {
    std::vector<Entry> entries;
    entries.reserve(std::size(destinations));
    for (const auto& target : destinations) {
        auto& entry = entries.emplace_back();
        AddTranslations(entry.labels, target.title);
        AddTranslations(entry.details, target.description);
        AddTranslations(entry.sections, target.section);
        AddTranslations(entry.pages, SettingPageLabel(target.page));

        auto aliases = target.aliases;
        while (!aliases.empty()) {
            const auto end = aliases.find(L'|');
            const auto term = aliases.substr(0, end);
            Add(entry.aliases, term);
            if (std::any_of(term.begin(), term.end(), [](wchar_t c) { return c >= 0x3400; }))
                Add(entry.aliases, l10n::ToTraditional(term));
            if (end == std::wstring_view::npos) break;
            aliases.remove_prefix(end + 1);
        }
        for (const auto& setting : app::actions::SettingDefs()) {
            if (setting.label != target.title) continue;
            for (const auto& choice : setting.choices) {
                if (choice.key) AddTranslations(entry.details, choice.label);
            }
            break;
        }
        switch (target.title) {
        case I::FolderCardLook:
            for (I id : {I::FolderCardMix, I::FolderCardSilver, I::FolderCardChampagne, I::FolderCardViolet,
                         I::FolderCardCrimson, I::FolderCardJade, I::FolderCardMist, I::FolderCardPlum})
                AddTranslations(entry.details, id);
            break;
        case I::QuickPreview:
        case I::PreviewPacks:
            for (I id : {I::SupportedFormats, I::PreviewPack, I::PreviewPacks, I::SystemExtensions, I::ModernImageFormats,
                         I::RAWCameraPhotos, I::ArcFamArchive})
                AddTranslations(entry.details, id);
            Add(entry.details, L"preview packs");
            break;
        case I::PreviewTrigger:
            for (I id : {I::OpenPreviews, I::Space, I::Hover, I::SelectAFileAndPressSpace,
                         I::RestThePointerOnAFileForAPreviewCardSpaceStillOpensTheFullPr})
                AddTranslations(entry.details, id);
            break;
        default: break;
        }
    }
    return entries;
}

std::wstring_view WithoutRequest(std::wstring_view text) {
    if (text.size() <= 3) return text;
    for (std::wstring_view prefix : {L"请帮我", L"請幫我", L"我想", L"如何", L"怎样", L"怎樣", L"怎么", L"怎麼",
                                     L"不要", L"不想", L"能不能", L"想要", L"可以", L"禁用", L"开启", L"開啟",
                                     L"关闭", L"關閉", L"取消", L"关掉", L"關掉", L"打开", L"打開"}) {
        if (text.starts_with(prefix)) text.remove_prefix(prefix.size());
    }
    for (std::wstring_view suffix : {L"在哪里设置", L"在哪裡設定", L"在哪里", L"在哪裡", L"在哪儿",
                                     L"怎么关", L"怎么开", L"在哪", L"怎么办", L"吗", L"嗎", L"功能", L"设置", L"設定"}) {
        if (text.ends_with(suffix)) {
            text.remove_suffix(suffix.size());
            break;
        }
    }
    return text;
}

bool Contains(const Words& words, std::wstring_view key) {
    return std::any_of(words.begin(), words.end(), [key](const auto& word) {
        return word.find(key) != std::wstring::npos;
    });
}

int Score(const Entry& entry, std::wstring_view key, bool part = false) {
    if (std::find(entry.labels.begin(), entry.labels.end(), key) != entry.labels.end()) return 120;
    if (std::find(entry.aliases.begin(), entry.aliases.end(), key) != entry.aliases.end()) return 112;
    if (std::any_of(entry.labels.begin(), entry.labels.end(), [key](const auto& word) { return word.starts_with(key); }))
        return 104;
    if (Contains(entry.labels, key)) return 95;
    if (Contains(entry.aliases, key)) return 83;
    if (Contains(entry.details, key)) return 65;
    if (Contains(entry.sections, key)) return 47;
    // A whole category name may list its settings. A fragment such as "窗口"
    // only qualifies a more specific term, so it cannot flood results by itself.
    if (part ? Contains(entry.pages, key) : std::find(entry.pages.begin(), entry.pages.end(), key) != entry.pages.end())
        return 41;
    return 0;
}

struct Match {
    size_t position;
    int score;
};

std::vector<Match> Rank(std::wstring_view query) {
    Words words;
    const auto key = Normalize(query, &words);
    if (key.empty()) return {};
    static const auto entries = BuildIndex();
    const auto shorter = WithoutRequest(key);
    const bool pinyin = key.size() >= 3 && index::PinyinEligible(key);
    std::vector<Match> matches;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        int score = Score(entry, key);
        if (shorter != key && shorter.size() >= 2)
            score = (std::max)(score, Score(entry, shorter) - 8);
        if (score < 74 && words.size() > 1 && std::all_of(words.begin(), words.end(),
                [&](const auto& word) { return Score(entry, word, true) > 0; }))
            score = 74;
        if (!score && pinyin && !entry.labels.empty() && index::FindPinyinMatch(entry.labels.front(), key))
            score = 60;
        if (score > 0) matches.push_back({i, score});
    }
    std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        return a.score > b.score;
    });
    return matches;
}

} // namespace settings_search

std::vector<ui::FluentMenuItem> FilterSettings(const std::wstring& query) {
    // Retain only positions across paints. Language changes affect the rendered
    // labels immediately without invalidating the multilingual index.
    static thread_local std::wstring previous;
    static thread_local std::vector<settings_search::Match> matches;
    if (previous != query) {
        matches = settings_search::Rank(query);
        previous = query;
    }
    std::vector<ui::FluentMenuItem> items;
    items.reserve(matches.size());
    for (const auto& match : matches) {
        const auto& target = destinations[match.position];
        auto item = Item(static_cast<int>(match.position) + 1, target.title);
        item.shortcut = DestinationCategory(target.page);
        items.push_back(std::move(item));
    }
    if (items.empty()) {
        auto item = Item(0, I::SettingsNoMatches);
        item.enabled = false;
        items.push_back(std::move(item));
    }
    return items;
}
