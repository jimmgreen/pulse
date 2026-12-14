#include "text.h"
#include <windows.h>
#include <array>
#include <atomic>
#include <string>

namespace text {
namespace {
struct Row { Id id; const char* zh; const char* tw; const char* en; };
constexpr Row kRows[] = {
#define PULSE_ARCHIVE_STRING(name, zh, tw, en) {Id::name, zh, tw, en},
#include "password_strings.inc"
#undef PULSE_ARCHIVE_STRING
    {Id::CmdSmart, "智能解压", "智慧解壓縮", "Smart extract"},
    {Id::CmdFolder, "解压到同名文件夹", "解壓縮到同名資料夾", "Extract to folder"},
    {Id::CmdTo, "解压到…", "解壓縮到…", "Extract to…"},
    {Id::CmdTest, "测试压缩包", "測試壓縮檔", "Test archive"},
    {Id::CmdAdd, "添加到压缩包…", "加入壓縮檔…", "Add to archive…"},
    {Id::CmdAdd7z, "压缩为 7z", "壓縮為 7z", "Compress to 7z"},
    {Id::CmdAddZip, "压缩为 zip", "壓縮為 zip", "Compress to zip"},
    {Id::CmdHash, "计算校验值", "計算校驗值", "Compute checksums"},
    {Id::TaskExtract, "解压 {name}", "解壓縮 {name}", "Extracting {name}"},
    {Id::TaskTest, "测试 {name}", "測試 {name}", "Testing {name}"},
    {Id::TaskCompress, "压缩为 {name}", "壓縮為 {name}", "Compressing to {name}"},
    {Id::TaskHash, "计算校验值", "計算校驗值", "Computing checksums"},
    {Id::TaskType, "7-Zip", "7-Zip", "7-Zip"},
    {Id::PasswordTitle, "需要密码", "需要密碼", "Password required"},
    {Id::PasswordMessage, "“{name}”已加密，请输入密码。", "「{name}」已加密，請輸入密碼。", "\"{name}\" is encrypted. Enter its password."},
    {Id::PasswordRetry, "密码不正确，请重新输入“{name}”的密码。", "密碼不正確，請重新輸入「{name}」的密碼。", "Wrong password. Enter the password for \"{name}\" again."},
    {Id::PasswordLabel, "密码", "密碼", "Password"},
    {Id::Ok, "确定", "確定", "OK"},
    {Id::Cancel, "取消", "取消", "Cancel"},
    {Id::AddTitle, "添加到压缩包", "加入壓縮檔", "Add to archive"},
    {Id::AddName, "压缩包名称", "壓縮檔名稱", "Archive name"},
    {Id::AddFormat, "格式", "格式", "Format"},
    {Id::AddLevel, "压缩等级", "壓縮等級", "Compression level"},
    {Id::AddVolume, "分卷大小", "分割大小", "Split into volumes"},
    {Id::AddPassword, "密码（留空则不加密）", "密碼（留空則不加密）", "Password (leave empty for none)"},
    {Id::AddConfirm, "再次输入密码", "再次輸入密碼", "Confirm password"},
    {Id::AddEncryptNames, "同时加密文件名", "同時加密檔案名稱", "Encrypt file names too"},
    {Id::AddZipMethod, "ZIP 加密方式", "ZIP 加密方式", "ZIP encryption"},
    {Id::AddSolid, "固实压缩（体积更小，单个文件解压稍慢）", "固實壓縮（檔案更小，單獨解壓縮稍慢）", "Solid archive (smaller, slower to extract single files)"},
    {Id::AddStart, "压缩", "壓縮", "Compress"},
    {Id::AddMismatch, "两次输入的密码不一致。", "兩次輸入的密碼不一致。", "The passwords do not match."},
    {Id::AddBadName, "名称不能为空，也不能包含 \\ / : * ? \" < > |", "名稱不能為空，也不能包含 \\ / : * ? \" < > |", "The name cannot be empty or contain \\ / : * ? \" < > |"},
    {Id::AddEncryptSection, "加密", "加密", "Encryption"},
    {Id::Level0, "仅存储", "僅儲存", "Store"},
    {Id::Level1, "最快", "最快", "Fastest"},
    {Id::Level3, "快速", "快速", "Fast"},
    {Id::Level5, "标准", "標準", "Normal"},
    {Id::Level7, "最大", "最大", "Maximum"},
    {Id::Level9, "极限", "極限", "Ultra"},
    {Id::VolumeNone, "不分卷", "不分割", "No split"},
    {Id::ZipAes, "AES-256（推荐）", "AES-256（建議）", "AES-256 (recommended)"},
    {Id::ZipCrypto, "ZipCrypto（兼容旧软件）", "ZipCrypto（相容舊軟體）", "ZipCrypto (old software)"},
    {Id::HashTitle, "校验值", "校驗值", "Checksums"},
    {Id::HashCopy, "复制并关闭", "複製並關閉", "Copy and close"},
    {Id::Close, "关闭", "關閉", "Close"},
    {Id::ErrWrongPassword, "密码不正确。", "密碼不正確。", "Wrong password."},
    {Id::ErrNoPassword, "未输入密码，已取消。", "未輸入密碼，已取消。", "No password entered; cancelled."},
    {Id::ErrUnsupported, "不是 7-Zip 能打开的压缩包。", "不是 7-Zip 能開啟的壓縮檔。", "Not an archive 7-Zip can open."},
    {Id::ErrDamaged, "压缩包已损坏：", "壓縮檔已損毀：", "The archive is damaged: "},
    {Id::ErrIo, "读写文件失败：", "讀寫檔案失敗：", "File error: "},
    {Id::ErrStage, "无法在目标位置准备临时文件夹。", "無法在目標位置準備暫存資料夾。", "Cannot prepare a staging folder at the destination."},
    {Id::ErrCommit, "无法把结果交给 Pulse 发布。", "無法把結果交給 Pulse 發佈。", "Cannot hand the result to Pulse."},
    {Id::ErrLinks, "已跳过 {name} 个链接（不会解压符号链接或硬链接）。", "已略過 {name} 個連結（不會解壓縮符號連結或硬連結）。", "Skipped {name} link(s): symbolic and hard links are not extracted."},
    {Id::ErrSkipped, "已跳过 {name} 个链接或连接点（不会跟随）。", "已略過 {name} 個連結或連接點（不會跟隨）。", "Skipped {name} link(s) or junction(s); they are not followed."},
    {Id::ErrUnsafePath, "压缩包里有不安全的路径，已停止以免写到目标文件夹之外：", "壓縮檔中有不安全的路徑，已停止以免寫到目標資料夾之外：", "The archive contains a path that could write outside the destination, so it was stopped: "},
    {Id::WaitingHost, "等待确认并写入文件…", "等待確認並寫入檔案…", "Waiting for confirmation and writing files…"},
    {Id::TestOk, "测试通过，没有发现错误。", "測試通過，沒有發現錯誤。", "Test passed; no errors found."},
    {Id::SettingsTitle, "7-Zip", "7-Zip", "7-Zip"},
    {Id::SettingsFormat, "默认压缩格式", "預設壓縮格式", "Default format"},
    {Id::SettingsLevel, "默认压缩等级", "預設壓縮等級", "Default level"},
    {Id::SettingsDestination, "“解压到…”默认位置", "「解壓縮到…」預設位置", "Default location for \"Extract to…\""},
    {Id::SettingsDestinationHint, "留空则使用压缩包所在文件夹", "留空則使用壓縮檔所在資料夾", "Empty uses the archive's folder"},
    {Id::SettingsBrowse, "浏览…", "瀏覽…", "Browse…"},
    {Id::SettingsSave, "保存", "儲存", "Save"},
    {Id::SettingsReload, "重新载入", "重新載入", "Reload"},
    {Id::SettingsNote, "智能：压缩包里只有一个文件夹或文件时直接放出来，否则放进同名文件夹。写入经过 Pulse 的文件操作，可撤销。", "智慧：壓縮檔裡只有一個資料夾或檔案時直接放出來，否則放進同名資料夾。寫入經過 Pulse 的檔案作業，可復原。", "Smart: an archive with one folder or file is extracted as is; otherwise into a folder named after it. Writes go through Pulse file operations and can be undone."},
    {Id::SettingsLoading, "正在载入…", "正在載入…", "Loading…"},
    {Id::SettingsSaved, "已保存。", "已儲存。", "Saved."},
    {Id::SettingsFailed, "设置未能读取或保存，请重试。", "設定未能讀取或儲存，請重試。", "Settings could not be loaded or saved. Try again."},
    {Id::SettingsBadPath, "请填写本机磁盘上的完整路径，或留空。", "請填寫本機磁碟上的完整路徑，或留空。", "Use a full path on a local drive, or leave it empty."},
    {Id::SettingsEngine, "引擎：7-Zip 26.00 · 支持 {name} 种格式", "引擎：7-Zip 26.00 · 支援 {name} 種格式", "Engine: 7-Zip 26.00 · {name} formats"},
    {Id::SettingsMode, "右键“解压”时", "右鍵「解壓縮」時", "Extract does"},
    {Id::ModeSmart, "智能解压", "智慧解壓縮", "Smart extract"},
    {Id::ModeFolder, "总是放进同名文件夹", "一律放進同名資料夾", "Always into a folder named after it"},
    {Id::ModeHere, "直接解压到当前位置", "直接解壓縮到目前位置", "Straight into the location"},
    {Id::SettingsLocation, "解压到", "解壓縮到", "Extract into"},
    {Id::LocationBeside, "压缩包所在文件夹", "壓縮檔所在資料夾", "The archive's folder"},
    {Id::LocationFixed, "固定文件夹", "固定資料夾", "A fixed folder"},
    {Id::SettingsExtractSection, "解压", "解壓縮", "Extracting"},
    {Id::SettingsCompressSection, "压缩", "壓縮", "Compressing"},
    {Id::SettingsCompressNote, "右键“快速压缩”直接按这里的格式和等级生成压缩包，不再弹窗；需要密码或分卷时用“添加到压缩包…”。", "右鍵「快速壓縮」直接按這裡的格式和等級產生壓縮檔，不再彈窗；需要密碼或分割時用「加入壓縮檔…」。", "Quick compress uses this format and level with no dialog; use Add to archive… for passwords or volumes."},
    {Id::SettingsPasswordSection, "密码", "密碼", "Passwords"},
    {Id::SettingsRemember, "记住本次输入过的密码，解压时先自动尝试（只在内存中，退出 Pulse 即清除）", "記住本次輸入過的密碼，解壓縮時先自動嘗試（只在記憶體中，結束 Pulse 即清除）", "Remember passwords entered this session and try them first (memory only, cleared when Pulse exits)"},
    {Id::CmdHere, "解压到此处", "解壓縮到此處", "Extract here"},
    {Id::CmdFixed, "解压到固定文件夹", "解壓縮到固定資料夾", "Extract to the fixed folder"},
    {Id::CmdQuick, "快速压缩为 {name}", "快速壓縮為 {name}", "Quick compress to {name}"},
    {Id::SourceMore, "{name} 和另外 {count} 项", "{name} 和另外 {count} 項", "{name} and {count} more"},
    {Id::SourceSaveTo, "保存到 {name}", "儲存到 {name}", "Saves to {name}"},
    {Id::Fmt7z, "压缩率最高，可加密文件名。需要 7-Zip 或 Pulse 打开。", "壓縮率最高，可加密檔案名稱。需要 7-Zip 或 Pulse 開啟。", "Smallest archives; can hide file names. Opens in 7-Zip or Pulse."},
    {Id::FmtZip, "兼容性最好，Windows、macOS 和手机都能直接打开。", "相容性最好，Windows、macOS 和手機都能直接開啟。", "Most compatible: Windows, macOS and phones open it directly."},
    {Id::FmtTar, "只打包不压缩，保留 Linux 权限信息。", "只封裝不壓縮，保留 Linux 權限資訊。", "Bundles without compressing; keeps Linux permissions."},
    {Id::FmtTarGz, "Linux 和 macOS 上最常见，不支持加密。", "Linux 和 macOS 上最常見，不支援加密。", "The usual choice on Linux and macOS; no encryption."},
    {Id::FmtTarXz, "比 tar.gz 更小，压缩较慢，不支持加密。", "比 tar.gz 更小，壓縮較慢，不支援加密。", "Smaller than tar.gz, slower to make; no encryption."},
    {Id::FmtTarBz2, "较老的 Linux 发行格式，不支持加密。", "較舊的 Linux 發行格式，不支援加密。", "An older Linux format; no encryption."},
    {Id::LevelTar, "tar 不压缩", "tar 不壓縮", "tar does not compress"},
    {Id::ProtectTitle, "设置密码", "設定密碼", "Password protect"},
    {Id::ProtectOff, "不加密", "不加密", "Not encrypted"},
    {Id::Protect7z, "使用 AES-256 加密", "使用 AES-256 加密", "Encrypted with AES-256"},
    {Id::ProtectZip, "在下方选择加密方式", "在下方選擇加密方式", "Choose the encryption below"},
    {Id::AddMore, "更多选项", "更多選項", "More options"},
    {Id::VolumeDesc, "大文件拆成多个 .001、.002… 便于传输", "大檔案拆成多個 .001、.002… 方便傳輸", "Splits into .001, .002… for easier transfer"},
    {Id::SolidTitle, "固实压缩", "固實壓縮", "Solid archive"},
    {Id::SolidDesc, "体积更小，单独取出某个文件会稍慢", "檔案更小，單獨取出某個檔案會稍慢", "Smaller; taking out a single file is slower"},
    {Id::PasswordHint, "这个压缩包已加密，输入密码后继续解压。", "這個壓縮檔已加密，輸入密碼後繼續解壓縮。", "This archive is encrypted. Enter its password to continue."},
    {Id::PasswordWrong, "密码不正确，请重新输入。", "密碼不正確，請重新輸入。", "Wrong password. Try again."},
    {Id::PasswordMemory, "本次运行期间会记住，同一密码的其他压缩包自动解开。可在扩展设置里关闭。", "本次執行期間會記住，同一密碼的其他壓縮檔自動解開。可在擴充設定裡關閉。", "Remembered until Pulse exits, so other archives with it open by themselves. You can turn this off in the extension settings."},
    {Id::PasswordStart, "解压", "解壓縮", "Extract"},
    {Id::HashVerify, "核对", "核對", "Verify"},
    {Id::HashVerifyHint, "粘贴网站公布的值，自动比对", "貼上網站公布的值，自動比對", "Paste the published value to compare"},
    {Id::HashVerifyPlaceholder, "粘贴 CRC32、SHA-1 或 SHA-256", "貼上 CRC32、SHA-1 或 SHA-256", "Paste a CRC32, SHA-1 or SHA-256"},
    {Id::HashMatch, "✓ 与 {name} 一致", "✓ 與 {name} 一致", "✓ Matches {name}"},
    {Id::HashNoMatch, "✗ 与这些值都不一致", "✗ 與這些值都不一致", "✗ Matches none of these values"},
    {Id::HashCopyAll, "复制全部", "複製全部", "Copy all"},
    {Id::HashBytes, "{name} 字节", "{name} 位元組", "{name} bytes"},
    {Id::HeroTitle, "7-Zip 压缩与解压", "7-Zip 壓縮與解壓縮", "7-Zip compression"},
    {Id::HeroDetail, "Pulse 官方 · 7-Zip 26.00 引擎，支持 {name} 种格式", "Pulse 官方 · 7-Zip 26.00 引擎，支援 {name} 種格式", "Pulse official · 7-Zip 26.00 engine, {name} formats"},
    {Id::AutoSaved, "改动会自动保存", "變更會自動儲存", "Changes save automatically"},
    {Id::ModeTitle, "右键“解压”的方式", "右鍵「解壓縮」的方式", "What Extract does"},
    {Id::ModeDesc, "决定菜单里第一项叫什么、做什么", "決定選單第一項叫什麼、做什麼", "Names and sets the first menu command"},
    {Id::MenuShows, "右键菜单显示：{name}", "右鍵選單顯示：{name}", "Menu shows: {name}"},
    {Id::ModeSmartDesc, "只有一个文件夹或文件时直接放出来，否则放进同名文件夹", "只有一個資料夾或檔案時直接放出來，否則放進同名資料夾", "One folder or file comes out as is; otherwise into a folder named after the archive"},
    {Id::ModeFolderDesc, "菜单显示为“解压到同名文件夹”", "選單顯示為「解壓縮到同名資料夾」", "The menu reads \"Extract to folder\""},
    {Id::ModeHereDesc, "菜单显示为“解压到此处”", "選單顯示為「解壓縮到此處」", "The menu reads \"Extract here\""},
    {Id::LocationTitle, "解压到", "解壓縮到", "Extract into"},
    {Id::LocationFixedDesc, "所有压缩包都解压到同一个文件夹", "所有壓縮檔都解壓縮到同一個資料夾", "Every archive goes to the same folder"},
    {Id::QuickFormatTitle, "快速压缩格式", "快速壓縮格式", "Quick compress format"},
    {Id::QuickFormatDesc, "右键“快速压缩为 {name}”直接生成，不弹窗", "右鍵「快速壓縮為 {name}」直接產生，不彈窗", "\"Quick compress to {name}\" makes it with no dialog"},
    {Id::QuickLevelTitle, "快速压缩等级", "快速壓縮等級", "Quick compress level"},
    {Id::QuickLevelDesc, "等级越高越小，也越慢", "等級越高越小，也越慢", "Higher is smaller and slower"},
    {Id::RememberTitle, "记住本次输入的密码", "記住本次輸入的密碼", "Remember passwords this session"},
    {Id::RememberDesc, "解压时先自动尝试，只保存在内存中，退出 Pulse 即清除", "解壓縮時先自動嘗試，只保存在記憶體中，結束 Pulse 即清除", "Tried first when extracting; kept in memory only and cleared when Pulse exits"},
    {Id::RarNote, "RAR 只能解压：7-Zip 不提供 RAR 压缩。", "RAR 只能解壓縮：7-Zip 不提供 RAR 壓縮。", "RAR can be extracted only: 7-Zip cannot create RAR archives."},
    {Id::MenuSection, "右键菜单", "右鍵選單", "Context menu"},
    {Id::PlacementTitle, "菜单位置", "選單位置", "Placement"},
    {Id::PlacementDesc, "7-Zip 命令在右键菜单里的位置", "7-Zip 命令在右鍵選單中的位置", "Where the 7-Zip commands appear in the context menu"},
    {Id::PlacementTop, "直接显示在第一层", "直接顯示在第一層", "Right in the menu"},
    {Id::PlacementTopDesc, "常用命令一步可达，标题下方说明结果", "常用命令一步可達，標題下方說明結果", "One click away, with the result shown under each command"},
    {Id::PlacementSub, "收进“7-Zip”子菜单", "收進「7-Zip」子選單", "In a 7-Zip submenu"},
    {Id::PlacementSubDesc, "菜单更短，多一步点击", "選單更短，多一步點擊", "A shorter menu, one more click"},
    {Id::CommandsTitle, "显示的命令", "顯示的命令", "Commands shown"},
    {Id::CommandsDesc, "关闭的命令不再出现在右键菜单里；选中的文件不适用时命令本来就不会出现", "關閉的命令不再出現在右鍵選單中；選取的檔案不適用時命令本來就不會出現", "Commands turned off leave the context menu; a command only appears when the selection suits it anyway"},
    {Id::CmdExtractSwitch, "解压（按上方选择的方式）", "解壓縮（依上方選擇的方式）", "Extract (as chosen above)"},
    {Id::CmdQuickSwitch, "快速压缩（按上方的格式和等级）", "快速壓縮（依上方的格式與等級）", "Quick compress (format and level above)"},
    {Id::HintSmart, "解压到 {stem}\\，单层直接放出", "解壓縮到 {stem}\\，單層直接放出", "To {stem}\\, or as is if single"},
    {Id::HintFolder, "解压到 {stem}\\", "解壓縮到 {stem}\\", "To {stem}\\"},
    {Id::HintHere, "解压到当前文件夹", "解壓縮到目前資料夾", "Into this folder"},
    {Id::HintFixed, "解压到 {name}\\{stem}\\", "解壓縮到 {name}\\{stem}\\", "To {name}\\{stem}\\"},
    {Id::HintFixedHere, "解压到 {name}", "解壓縮到 {name}", "Into {name}"},
    {Id::HintQuick, "保存为 {base}{name} · {count}", "儲存為 {base}{name} · {count}", "Saves {base}{name} · {count}"},
    {Id::HintTar, "保存为 {base}.tar", "儲存為 {base}.tar", "Saves {base}.tar"},
    {Id::DialogCaption, "Pulse · 7-Zip", "Pulse · 7-Zip", "Pulse · 7-Zip"},
    {Id::StepUnpack, "解压到临时位置", "解壓縮到暫存位置", "Unpack to a temporary folder"},
    {Id::StepWrite, "写入目标 · 可撤销", "寫入目標 · 可復原", "Write to the destination · undoable"},
    {Id::NoteUnpack, "解压完成前目标文件夹不会改动", "解壓縮完成前目標資料夾不會變動", "The destination stays unchanged until unpacking finishes"},
    {Id::NoteWrite, "写入后可以撤销", "寫入後可以復原", "You can undo this once it is written"},
    {Id::NoteCompress, "取消后不会留下不完整的压缩包", "取消後不會留下不完整的壓縮檔", "Cancelling leaves no partial archive behind"},
    {Id::SafeUnchanged, "目标文件夹没有任何改动，临时文件已清理。", "目標資料夾沒有任何變動，暫存檔已清除。", "Nothing in the destination changed, and temporary files were removed."},
    {Id::SafeNoArchive, "没有留下不完整的压缩包，临时文件已清理。", "沒有留下不完整的壓縮檔，暫存檔已清除。", "No partial archive was left behind, and temporary files were removed."},
    {Id::DetailWrongPassword, "可以重新输入，或者检查大小写和输入法。", "可以重新輸入，或檢查大小寫和輸入法。", "Try again, and check Caps Lock and the input method."},
    {Id::DetailDamaged, "数据和记录的校验值不一致，可能下载不完整或磁盘出错。", "資料和記錄的校驗值不一致，可能下載不完整或磁碟出錯。", "The data does not match its recorded checksum; the download may be incomplete or the disk may have errors."},
    {Id::ActionRetry, "重试", "重試", "Retry"},
    {Id::ActionPassword, "重新输入密码", "重新輸入密碼", "Enter password again"},
    {Id::RememberSwitch, "记住本次输入的密码", "記住本次輸入的密碼", "Remember this password"},
    {Id::ResultExtracted, "已解压到 {name}", "已解壓縮到 {name}", "Extracted to {name}"},
    {Id::ResultCompressed, "已压缩为 {name}", "已壓縮為 {name}", "Compressed to {name}"},
    {Id::ResultItems, "{count} 个项目", "{count} 個項目", "{count} items"},
    {Id::ResultTook, "用时 {count} 秒", "用時 {count} 秒", "took {count} s"},
    {Id::TestOkDetail, "{count} 个文件全部读出，校验值一致。", "{count} 個檔案全部讀出，校驗值一致。", "All {count} files read back with matching checksums."},
    {Id::StatFiles, "文件", "檔案", "Files"},
    {Id::StatUnpacked, "解压后", "解壓縮後", "Unpacked"},
    {Id::StatRatio, "压缩率", "壓縮率", "Ratio"},
    {Id::StatFormat, "格式", "格式", "Format"},
    {Id::StatTime, "用时", "用時", "Time"},
    {Id::StatCount, "{count} 个", "{count} 個", "{count}"},
    {Id::StatRatioValue, "压缩到 {count}%", "壓縮到 {count}%", "{count}% of original"},
    {Id::StatSeconds, "{count} 秒", "{count} 秒", "{count} s"},
    {Id::Done, "完成", "完成", "Done"},
    {Id::RememberSwitchDesc, "本次运行期间，同一密码的其他压缩包自动解开", "本次執行期間，同一密碼的其他壓縮檔自動解開", "Until Pulse exits, other archives with this password open by themselves"},
    {Id::ErrWorkerCrashed, "7-Zip 工作进程意外退出，Pulse 未受影响。", "7-Zip 工作行程意外結束，Pulse 未受影響。", "The 7-Zip worker stopped unexpectedly. Pulse was not affected."},
    {Id::ErrWorkerTimedOut, "7-Zip 工作进程响应超时，已安全终止。", "7-Zip 工作行程回應逾時，已安全終止。", "The 7-Zip worker stopped responding and was safely terminated."},
    {Id::ErrWorkerMemory, "压缩包所需内存超出安全上限，已终止工作进程。", "壓縮檔所需記憶體超出安全上限，已終止工作行程。", "The archive exceeded the worker memory limit and was safely stopped."},
    {Id::DetailWorkerIsolated, "解码在独立受限进程中运行；Pulse 主程序未受影响，可按需重试。", "解碼在獨立受限行程中執行；Pulse 主程式未受影響，可按需重試。", "Decoding runs in an isolated worker process; Pulse was not affected and you can retry."},
    {Id::TakeFailed, "无法写入文件关联，请稍后重试", "無法寫入檔案關聯，請稍後重試", "Could not write the file associations. Try again later."},
    {Id::TypeArchive, "{name} 压缩文件", "{name} 壓縮檔", "{name} archive"},
    {Id::TypeBundle, "{name} 归档文件", "{name} 封存檔", "{name} archive"},
    {Id::TypeCab, "CAB 安装包", "CAB 安裝套件", "CAB package"},
    {Id::VerbPreview, "在 Pulse 中打开", "在 Pulse 中開啟", "Open in Pulse"},
    {Id::AppDescription, "用 Pulse 和 7-Zip 解压与预览压缩包", "用 Pulse 和 7-Zip 解壓縮與預覽壓縮檔", "Extract and preview archives with Pulse and 7-Zip"},
    {Id::CmdBrowseArchive, "打开浏览", "開啟瀏覽", "Open archive"},
    {Id::CmdBrowseDetail, "在当前标签页浏览压缩包内文件", "在目前分頁瀏覽壓縮檔內檔案", "Browse archive contents in Pulse"},
    {Id::TabGeneral, "常规设置", "一般設定", "General"},
    {Id::TabFormats, "支持格式", "支援格式", "Formats"},
    {Id::FormatsRwTitle, "读取与写入", "讀取與寫入", "Read & write"},
    {Id::FormatsRoTitle, "只读浏览与解压", "唯讀瀏覽與解壓", "Read-only"},
    {Id::SidePreviewTitle, "右键菜单效果", "右鍵選單效果", "Menu preview"},
    {Id::SidePreviewDetail, "示例：backup.zip", "範例：backup.zip", "Sample: backup.zip"},
    {Id::VfsUnavailable, "当前无法打开虚拟目录，请改用提取功能。", "目前無法開啟虛擬目錄，請改用解壓縮功能。", "Archive browsing is unavailable right now."},
    {Id::TakeSection, "接管压缩包", "接管壓縮檔", "Archive files"},
    {Id::TakeTitle, "接管压缩包", "接管壓縮檔", "Open archives with Pulse"},
    {Id::TakeDesc, "双击压缩包由 Pulse 打开（方式见下方「双击压缩包时」），压缩包换上按格式区分的图标。别的压缩软件正在打开的格式不动，点下面的格式可以单独开关。关掉时恢复原来的关联。", "按兩下壓縮檔由 Pulse 開啟（方式見下方「按兩下壓縮檔時」），壓縮檔換上依格式區分的圖示。其他壓縮軟體正在開啟的格式不動，點下面的格式可以單獨開關。關閉時還原原來的關聯。", "Archives you double-click open with Pulse (choose how below), and give archives an icon for each format. Formats another archiver opens are left alone; click a format below to include or skip it. Turning this off restores the previous associations."},
    {Id::TakeBusy, "正在注册图标和关联，并通知资源管理器刷新图标…", "正在註冊圖示和關聯，並通知檔案總管重新整理圖示…", "Registering icons and associations, and asking File Explorer to refresh…"},
    {Id::TakeWinSettings, "在 Windows 里一次设好", "在 Windows 裡一次設好", "Set them all in Windows"},
    {Id::TakeConfirmEach, "逐个确认", "逐一確認", "Confirm one by one"},
    {Id::TakeAskSet, "设为 Pulse…", "設為 Pulse…", "Use Pulse…"},
    {Id::TakeAskChange, "改为 Pulse…", "改為 Pulse…", "Switch to Pulse…"},
    {Id::DblTitle, "双击压缩包时", "按兩下壓縮檔時", "When you double-click an archive"},
    {Id::DblDesc, "右键菜单里的命令不变", "右鍵選單裡的命令不變", "Context menu commands stay the same"},
    {Id::DblOpen, "在 Pulse 里打开", "在 Pulse 裡開啟", "Open in Pulse"},
    {Id::DblOpenDesc, "在所在文件夹选中并预览内容，不解压", "在所在資料夾選中並預覽內容，不解壓", "Select it in its folder and preview the contents"},
    {Id::DblBrowseDesc, "像文件夹一样进入压缩包，里面的文件可直接打开", "像資料夾一樣進入壓縮檔，裡面的檔案可直接開啟", "Go inside like a folder and open files directly"},
    {Id::TakeStatusExtract, "Pulse 智能解压", "Pulse 智慧解壓", "Pulse smart extract"},
    {Id::TakeStatusOpen, "在 Pulse 中打开", "在 Pulse 中開啟", "Opens in Pulse"},
    {Id::TakeStatusOther, "现在由「{name}」打开", "現在由「{name}」開啟", "Opens with {name} now"},
    {Id::TakeStatusExcluded, "不接管", "不接管", "Not taken over"},
    {Id::TakeStatusExcludedWho, "不接管 · 由「{name}」打开", "不接管 · 由「{name}」開啟", "Not taken over · opens with {name}"},
    {Id::TakeStatusOff, "未接管", "未接管", "Not taken over"},
    {Id::TakeStatusOffWho, "未接管 · 由「{name}」打开", "未接管 · 由「{name}」開啟", "Not taken over · opens with {name}"},
    {Id::TakeStatusFree, "没有程序打开", "沒有程式開啟", "No program opens it"},
    {Id::TakeStatusUnknown, "关联状态未确认", "關聯狀態未確認", "Association not confirmed"},
    {Id::TakeOffHint, "打开后，下面这些格式双击就用 Pulse 解压，并换上压缩包图标。", "開啟後，下面這些格式按兩下就用 Pulse 解壓，並換上壓縮檔圖示。", "When on, these formats extract with Pulse on double-click and get archive icons."},
    {Id::TakeSummaryAsk, "已接管 {count} 种 · {name} 还要在 Windows 里确认一次", "已接管 {count} 種 · {name} 還要在 Windows 裡確認一次", "{count} taken over · {name} still need confirming once in Windows"},
    {Id::TakeSummaryDone, "已接管 {count} 种 · 全部完成", "已接管 {count} 種 · 全部完成", "{count} taken over · all done"},
    {Id::Recommended, "推荐", "推薦", "Recommended"},
    {Id::IconSection, "压缩包图标", "壓縮檔圖示", "Archive icons"},
    {Id::IconTitle, "图标样式", "圖示樣式", "Icon style"},
    {Id::IconDesc, "接管的格式用这套图标；切换后资源管理器和桌面会刷新图标，不影响关联和双击行为。", "接管的格式使用這套圖示；切換後檔案總管和桌面會重新整理圖示，不影響關聯和按兩下行為。", "Formats Pulse opens use this icon set. Switching refreshes icons in File Explorer and on the desktop; associations and double-click stay the same."},
    {Id::IconOffHint, "打开「接管压缩包」后可选。", "開啟「接管壓縮檔」後可選。", "Available when \"Open archives with Pulse\" is on."},
    {Id::IconDocument, "文档", "文件", "Document"},
    {Id::IconDocumentDesc, "白色文件页加格式色标签，和 Windows 11 的文件图标一致", "白色檔案頁加格式色標籤，和 Windows 11 的檔案圖示一致", "A white page with a label in the format's colour, like Windows 11 file icons"},
    {Id::IconFolder, "拉链文件夹", "拉鍊資料夾", "Zipper folder"},
    {Id::IconFolderDesc, "格式色的文件夹加一条短拉链，简单好认", "格式色的資料夾加一條短拉鍊，簡單好認", "A folder in the format's colour with a short zipper, easy to spot"},
    {Id::IconColor, "彩色文件", "彩色檔案", "Colour page"},
    {Id::IconColorDesc, "格式色的文件页加一条短拉链，保留文件的形状", "格式色的檔案頁加一條短拉鍊，保留檔案的形狀", "A page in the format's colour with a short zipper, keeping the file shape"},
    {Id::MenuDetailSmart, "单项直接放出 · 多项建同名文件夹", "單項直接放出 · 多項建同名資料夾", "One item lands as is · several get a folder"},
    {Id::MenuDetailFolder, "放进同名文件夹", "放進同名資料夾", "Into a folder named after the archive"},
    {Id::MenuDetailHere, "内容放在压缩包旁边", "內容放在壓縮檔旁邊", "Contents land next to the archive"},
    {Id::MenuDetailFixed, "放进 {name}", "放進 {name}", "Into {name}"},
    {Id::MenuDetailQuick, "{name} · {count}", "{name} · {count}", "{name} · {count}"},
    {Id::MenuSettings, "设置", "設定", "Settings"},
    {Id::PreviewArchive, "右键压缩包时", "右鍵壓縮檔時", "Right-click an archive"},
    {Id::PreviewFile, "右键普通文件时", "右鍵一般檔案時", "Right-click any other file"},
    {Id::ListSeparator, "、", "、", ", "},
};
std::atomic<int> g_host_language{-1};

int OsLanguage() {
    static const int language = [] {
        const LANGID id = GetUserDefaultUILanguage();
        if (PRIMARYLANGID(id) != LANG_CHINESE) return 2;
        const auto sub = SUBLANGID(id);
        return sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU ? 1 : 0;
    }();
    return language;
}
} // namespace

void SetHostLanguage(std::string_view language_tag) noexcept {
    if (language_tag.empty()) {
        g_host_language.store(-1, std::memory_order_release);
        return;
    }
    char lowered[32]{};
    const size_t limit = language_tag.size() < sizeof(lowered) ? language_tag.size() : sizeof(lowered) - 1;
    for (size_t i = 0; i < limit; ++i) {
        const unsigned char c = static_cast<unsigned char>(language_tag[i]);
        lowered[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    const std::string_view tag(lowered, limit);
    int resolved = 2; // MenuLanguage::EnUS
    if (tag.starts_with("zh-tw") || tag.starts_with("zh-hk") || tag.starts_with("zh-mo") || tag.starts_with("zh-hant")) {
        resolved = 1; // MenuLanguage::ZhTW
    } else if (tag == "zh" || tag.starts_with("zh-")) {
        resolved = 0; // MenuLanguage::ZhCN
    }
    g_host_language.store(resolved, std::memory_order_release);
}

MenuLanguage CurrentLanguage() noexcept {
    const int override_lang = g_host_language.load(std::memory_order_acquire);
    return static_cast<MenuLanguage>(override_lang >= 0 ? override_lang : OsLanguage());
}

const char* Get(Id id) {
    return Get(id, CurrentLanguage());
}
const char* Get(Id id, MenuLanguage language) {
    for (const auto& row : kRows)
        if (row.id == id) return language == MenuLanguage::ZhCN ? row.zh : language == MenuLanguage::ZhTW ? row.tw : row.en;
    return "";
}
std::string Format(Id id, const std::string& name, const std::string& count) {
    std::string value = Format(id, name);
    const auto at = value.find("{count}");
    if (at != std::string::npos) value.replace(at, 7, count);
    return value;
}
std::string Format(Id id, const std::string& name) {
    std::string value = Get(id);
    const auto at = value.find("{name}");
    if (at != std::string::npos) value.replace(at, 6, name);
    return value;
}
} // namespace text
