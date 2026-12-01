#define PULSE_DESKTOP_DRAG_TEST 1
#define PULSE_DESKTOP_PREVIEW_TEST 1
#define main DesktopPluginEntryForPreviewTest
#include "host/host_main.cpp"
#undef main
namespace {
struct DesktopPreviewHostTestPeer {
    static int Run() {
        int count=0,failed=0;
        auto check=[&](bool ok,const char* name){++count;failed+=!ok;std::printf("[%s] %s\n",ok?"PASS":"FAIL",name);};
        DesktopHostSession host({},0);
        const std::wstring paths[]={L"C:\\fixture\\报告.pdf",L"\\\\server\\share\\a b.docx",L"\\\\?\\C:\\fixture\\image.png"};
        for(const auto& path:paths) {
            host.test_preview_request_.clear();
            host.OpenQuickLookForPath(path);
            std::string routed;
            ipc::JsonFindString(host.test_preview_request_,"path",routed);
            std::string mode;
            ipc::JsonFindString(host.test_preview_request_,"mode",mode);
            check(ipc::Utf8ToWide(routed)==path && mode=="preview",
                  "file outside desktop snapshot reaches direct Pulse full-preview mode");
            check(!host.overlays_.IsOpen(),"file preview does not open the desktop thumbnail/excerpt overlay");
        }
        host.test_preview_request_.clear();
        host.interaction_.focused_path=paths[0];
        bool handled=false;
        host.OnSurfaceMessage(nullptr,WM_KEYDOWN,VK_SPACE,0,handled);
        check(handled&&!host.test_preview_request_.empty(),"Space dispatch requests Pulse preview for focused file");
        model::DesktopItem grouped;
        grouped.path=paths[0];grouped.name=L"报告.pdf";grouped.pinned_group_id="rule";
        host.state_.items.push_back(grouped);
        host.test_preview_request_.clear();host.OpenQuickLookForPath(grouped.path);
        check(!host.test_preview_request_.empty()&&!host.overlays_.IsOpen(),
              "file inside rule group uses the same full-preview route");
        for(const auto& path:{L"",L"relative.pdf",L"C:\\bad\nname.pdf"}) {
            host.test_preview_request_.clear();host.OpenQuickLookForPath(path);
            check(host.test_preview_request_.empty(),"invalid or empty preview path is ignored");
        }
        auto hover_mode=[&] { std::string value;ipc::JsonFindString(host.test_hover_request_,"mode",value);return value; };
        auto hovered_path=[&] { std::string value;ipc::JsonFindString(host.test_hover_request_,"path",value);return ipc::Utf8ToWide(value); };
        host.state_={};host.state_.settings.organize_enabled=true;host.state_.settings.tiles_enabled=true;
        grouped.pinned_group_id.clear();grouped.force_loose=true;grouped.loose_pos={24,44};
        host.state_.items={grouped};host.group_views_.clear();
        host.OnSurfaceMessage(nullptr,WM_MOUSEMOVE,0,MAKELPARAM(32,52),handled);
        check(hover_mode()=="hover_preview"&&hovered_path()==grouped.path,"loose file mouse-move sends hover candidate");
        host.test_hover_request_.clear();host.UpdateHoverPreviewAt(33,53);
        check(host.test_hover_request_.empty(),"same file hover does not flood requests or reset host dwell");
        host.OnSurfaceMessage(nullptr,WM_MOUSELEAVE,0,0,handled);
        check(hover_mode()=="dismiss_hover_preview"&&hovered_path()==grouped.path,"mouse leave cancels matching hover path");
        host.UpdateHoverPreviewAt(32,52);host.test_hover_request_.clear();
        host.interaction_.dragging_items=true;host.UpdateHoverPreviewAt(32,52);
        check(hover_mode()=="dismiss_hover_preview","drag start suppresses hover preview");
        host.interaction_.dragging_items=false;
        host.UpdateHoverPreviewAt(32,52);host.test_hover_request_.clear();host.state_.settings.icons_hidden=true;
        host.UpdateHoverPreviewAt(32,52);
        check(hover_mode()=="dismiss_hover_preview","hidden desktop cancels preview");
        host.state_.settings.icons_hidden=false;
        host.state_.items[0].force_loose=false;host.state_.items[0].pinned_group_id="rule";
        model::DesktopGroup rule;rule.id="rule";rule.x=240;rule.y=44;rule.cols=2;
        host.state_.groups={rule};host.group_views_=model::ComputeGroupViews(host.state_,0);
        const auto cell=model::GroupItemRect(host.group_views_[0],0);
        host.UpdateHoverPreviewAt(cell.x+8,cell.y+8);
        check(!cell.empty()&&hover_mode()=="hover_preview"&&hovered_path()==grouped.path,
              "rule-group file uses shared item hit geometry for hover");
        host.CancelHoverPreview();host.state_.groups.clear();host.group_views_.clear();host.state_.items.clear();
        model::DesktopTile tile;tile.id="downloads";tile.kind=model::TileKind::Downloads;tile.size={2,2};
        tile.free_placed=true;tile.x=24;tile.y=44;tile.w=tile.h=208;tile.live_content=true;tile.look.show_title=true;
        host.state_.tiles={tile};mount::MiniFolderItem row;row.path=paths[1];row.name=L"a b.docx";
        host.live_data_.download_items={row};
        const auto rr=render::DesktopRenderer::ListRowRect(tile.kind,D2D1::RectF(24,44,232,252),0,true);
        host.UpdateHoverPreviewAt(static_cast<int>(rr.left+10),static_cast<int>((rr.top+rr.bottom)/2));
        check(hover_mode()=="hover_preview"&&hovered_path()==row.path,"Downloads row sends its real file path");
        host.test_hover_request_.clear();host.OpenQuickLookForPath(row.path);
        check(hover_mode()=="dismiss_hover_preview"&&!host.test_preview_request_.empty(),
              "explicit preview cancels pending hover before opening full preview");
        // Folders: the same Pulse preview as files (Pulse shows them as a folder listing).
        host.state_.tiles.clear();host.live_data_.download_items.clear();host.test_preview_request_.clear();
        model::DesktopItem folder;folder.path=L"C:\\fixture\\项目 资料";folder.name=L"项目 资料";folder.is_folder=true;
        folder.force_loose=true;folder.loose_pos={24,44};
        host.state_.items={folder};host.state_.groups.clear();host.group_views_.clear();
        host.OpenQuickLookForPath(folder.path);
        {
            std::string routed,mode;ipc::JsonFindString(host.test_preview_request_,"path",routed);
            ipc::JsonFindString(host.test_preview_request_,"mode",mode);
            check(ipc::Utf8ToWide(routed)==folder.path&&mode=="preview"&&!host.overlays_.IsOpen(),
                  "Space / 快速查看 on a folder opens Pulse's preview, not the empty desktop overlay");
        }
        host.CancelHoverPreview();host.test_hover_request_.clear();
        host.UpdateHoverPreviewAt(32,52);
        check(hover_mode()=="hover_preview"&&hovered_path()==folder.path,"hovering a loose folder asks for its preview");
        host.CancelHoverPreview();
        host.state_.items[0].force_loose=false;host.state_.items[0].pinned_group_id="rule";
        {
            model::DesktopGroup g;g.id="rule";g.x=240;g.y=44;g.cols=2;
            host.state_.groups={g};host.group_views_=model::ComputeGroupViews(host.state_,0);
            const auto fcell=model::GroupItemRect(host.group_views_[0],0);
            host.test_hover_request_.clear();host.UpdateHoverPreviewAt(fcell.x+8,fcell.y+8);
            check(!fcell.empty()&&hover_mode()=="hover_preview"&&hovered_path()==folder.path,"hovering a folder in a group card asks for its preview");
            host.CancelHoverPreview();
        }

        // Ctrl+C / Ctrl+X: the selected items go on the clipboard as files.
        {
            HWND owner=CreateWindowExW(0,L"STATIC",L"",0,0,0,0,0,HWND_MESSAGE,nullptr,nullptr,nullptr);
            const std::wstring a=L"C:\\fixture\\报告.pdf",b=L"C:\\fixture\\项目 资料";
            host.interaction_.selected_paths={a,b};
            auto press=[&](WPARAM key,bool shift) {
                BYTE keys[256]{};GetKeyboardState(keys);
                keys[VK_CONTROL]=0x80;keys[VK_SHIFT]=shift?0x80:0;SetKeyboardState(keys);
                bool h=false;host.OnSurfaceMessage(owner,WM_KEYDOWN,key,0,h);
                keys[VK_CONTROL]=0;keys[VK_SHIFT]=0;SetKeyboardState(keys);
            };
            auto read=[&](std::vector<std::wstring>& files,DWORD& effect,std::wstring& text) {
                files.clear();effect=0;text.clear();
                bool opened=false;for(int i=0;i<40&&!(opened=OpenClipboard(nullptr)!=FALSE);++i) Sleep(5);
                if(!opened) return;
                if(HANDLE hd=GetClipboardData(CF_HDROP)) {
                    const UINT n=DragQueryFileW(static_cast<HDROP>(hd),0xFFFFFFFF,nullptr,0);
                    for(UINT i=0;i<n;++i){wchar_t buf[1024]{};DragQueryFileW(static_cast<HDROP>(hd),i,buf,1024);files.push_back(buf);}
                }
                if(HANDLE he=GetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT)))
                    if(auto* p=static_cast<DWORD*>(GlobalLock(he))){effect=*p;GlobalUnlock(he);}
                if(HANDLE ht=GetClipboardData(CF_UNICODETEXT))
                    if(auto* p=static_cast<const wchar_t*>(GlobalLock(ht))){text=p;GlobalUnlock(ht);}
                CloseClipboard();
            };
            auto same=[&](std::vector<std::wstring> files){std::sort(files.begin(),files.end());
                std::vector<std::wstring> want{a,b};std::sort(want.begin(),want.end());return files==want;};
            std::vector<std::wstring> files;DWORD effect=0;std::wstring text;
            press('C',false);read(files,effect,text);
            check(same(files)&&effect==DROPEFFECT_COPY,"Ctrl+C puts the selected file and folder on the clipboard as files (copy)");
            press('X',false);read(files,effect,text);
            check(same(files)&&effect==DROPEFFECT_MOVE,"Ctrl+X puts them on the clipboard as a cut");
            press('C',true);read(files,effect,text);
            check(files.empty()&&text.find(a)!=std::wstring::npos&&text.find(b)!=std::wstring::npos,
                  "Ctrl+Shift+C still copies the paths as text");
            host.interaction_.selected_paths.clear();
            DestroyWindow(owner);
        }
        std::printf("Desktop Pulse preview: %d cases, %d failures\n",count,failed);return failed?1:0;
    }
};
}
int main(){CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);const int r=DesktopPreviewHostTestPeer::Run();CoUninitialize();return r;}
