#define PULSE_DESKTOP_DRAG_TEST 1
#define main DesktopEntryForContractTest
#ifdef BASELINE_HOST
#include "baseline_host.cpp"
#else
#include "host/host_main.cpp"
#endif
#undef main

namespace {
struct DesktopDragHostTestPeer {
    static int Run() {
        static_assert(model::DragFrameAt({-100,900},{22,18},{0,0,80,90},{-80,15,800,600})==model::RectI{-80,525,80,90});
        static_assert(model::DragFrameAt({200,300},{22,18},{0,0,80,90},{7,8,50,60})==model::RectI{7,8,80,90});
        DesktopHostSession host({},0);
        host.state_.settings.organize_enabled = host.state_.settings.tiles_enabled = true;
        for (int i=0;i<3;++i) {
            model::DesktopTile t;
            t.id=std::to_string(i); t.kind=model::TileKind::Apps; t.size={1,1};
            t.free_placed=true; t.x=24+108*i; t.y=44; t.w=t.h=100;
            host.state_.tiles.push_back(t);
        }
        const auto original=model::SerializeModelStateJson(host.state_);
        host.drag_tile_undo_snapshot_=host.state_;
        host.dragging_tile_idx_=0;
        host.drag_offset_={};
        host.interaction_.dragging_tile=true;
        host.interaction_.dragging_tile_id="0";
#ifndef BASELINE_HOST
        host.tile_drag_session_.Begin(host.state_.tiles,0,host.PrimaryWorkAreaClient(),{},{});
#endif
        bool handled=false;
        host.OnSurfaceMessage(nullptr,WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(240,44),handled);
        int failed=0;
        auto check=[&](bool ok,const char* label) {
            failed+=!ok;std::printf("[%s] %s\n",ok?"PASS":"FAIL",label);
        };
        check(host.state_.tiles[0].x==240 && host.state_.tiles[1].x==132 && host.state_.tiles[2].x==240 &&
              host.interaction_.drag_tile_preview_rect.x==348 && host.interaction_.drag_tile_preview_rect.y==44,
              "host follows pointer 1:1 with stationary siblings and nearest-free-cell ghost preview");
        host.SaveModel();
        check(host.test_saved_model_==original,"host persists original tiles during preview");
        host.OnSurfaceMessage(nullptr,WM_CAPTURECHANGED,0,0,handled);
        check(host.state_.tiles[0].x==24 && host.state_.tiles[1].x==132 && host.state_.tiles[2].x==240 &&
              host.interaction_.drag_tile_preview_rect.empty(),
              "capture loss restores starting tile placement and clears ghost");
        // Use the production hit test, drag, button-up, layout and persistence path. No real files.
        host.state_.tiles.clear();
        auto& cfg=host.state_.settings;
        cfg.dock_enabled=false; cfg.tiles_enabled=false; cfg.icons_hidden=false;
        int cases=0;
        RECT current{};
        if(!SystemParametersInfoW(SPI_GETWORKAREA,0,&current,0)) return 2;
        const model::RectI desktop{current.left,current.top,current.right-current.left,current.bottom-current.top};
        std::printf("Windows work area: %d,%d %dx%d\n",desktop.x,desktop.y,desktop.w,desktop.h);
        for(const auto area:{model::RectI{0,0,1280,720},model::RectI{41,32,1365,731},model::RectI{0,0,1920,1032},desktop}){
        model::MonitorWorkArea monitor{};monitor.work_area=area;host.state_.monitors={monitor};
        const auto wa=host.PrimaryWorkAreaClient();
        for(auto size:{model::DesktopIconSize::Small,model::DesktopIconSize::Medium,model::DesktopIconSize::Large})
        for(bool grid:{false,true}) for(bool organize:{false,true}) {
            cfg.icon_size=size;cfg.align_to_grid=grid;cfg.organize_enabled=organize;
            const auto m=model::IconCellMetrics(size);
            int w=std::max(model::kLooseCellW,m.x+6),h=std::max(model::kLooseCellH,m.y+6);
            for(int dx=-1;dx<=1;++dx)for(int dy=-1;dy<=1;++dy){
                if(!dx&&!dy)continue;
                model::DesktopItem file{};file.name=L"edge.txt";file.path=L"C:\\fixture\\edge.txt";
                file.native_pos=file.loose_pos={wa.x+300,wa.y+240};
                host.state_.items={file};host.RecomputeLayout();
                const auto start=host.state_.items[0].loose_pos;
                const int x=dx<0?wa.x:dx>0?wa.right()-1:wa.x+wa.w/2;
                const int y=dy<0?wa.y:dy>0?wa.bottom()-1:wa.y+wa.h/2;
                host.OnSurfaceMessage(nullptr,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(start.x+23,start.y+31),handled);
                host.OnSurfaceMessage(nullptr,WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(x,y),handled);
                const auto ghost=host.interaction_.drag_item_preview_rect;
                const bool active=host.interaction_.dragging_items && ghost.w==w && ghost.h==h &&
                    ghost.x==std::clamp(x-23,wa.x,wa.right()-w)&&ghost.y==std::clamp(y-31,wa.y,wa.bottom()-h);
                host.OnSurfaceMessage(nullptr,WM_LBUTTONUP,0,MAKELPARAM(x,y),handled);
                const auto pos=host.state_.items[0].loose_pos;
                const bool at_edge=(!dx||pos.x==(dx<0?wa.x:wa.right()-w))&&(!dy||pos.y==(dy<0?wa.y:wa.bottom()-h));
                const bool grabbed=grid||((dx||pos.x==x-23)&&(dy||pos.y==y-31));
                model::DesktopModelState saved{};
                bool stable=model::DeserializeModelStateJson(host.test_saved_model_,saved)&&saved.items.size()==1;
                if(stable){host.state_.items=saved.items;host.RecomputeLayout();stable=host.state_.items[0].loose_pos==pos;}
                if(!active||!at_edge||!grabbed||!stable){
                    ++failed;std::printf("[FAIL] size=%d grid=%d organize=%d dir=%d,%d active=%d pos=%d,%d stable=%d\n",
                      int(size),grid,organize,dx,dy,active,pos.x,pos.y,stable);
                }
                ++cases;
            }
        }
        }
        // No final WM_MOUSEMOVE between leaving the tile and releasing on the desktop.
        cfg.tiles_enabled=true; cfg.organize_enabled=false; cfg.align_to_grid=false;
        const auto work_area=host.PrimaryWorkAreaClient();
        model::DesktopTile tray{}; tray.kind=model::TileKind::StagingTray; tray.id="tray";
        tray.free_placed=true; tray.x=work_area.x+work_area.w/2; tray.y=work_area.y+work_area.h/2; tray.w=tray.h=120;
        host.state_.tiles={tray};
        const auto from=host.state_.items[0].loose_pos;
        host.OnSurfaceMessage(nullptr,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(from.x+23,from.y+31),handled);
        host.OnSurfaceMessage(nullptr,WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(tray.x+40,tray.y+40),handled);
        check(host.interaction_.drop_target_tile_id==tray.id,"drag enters staging tile");
        host.OnSurfaceMessage(nullptr,WM_LBUTTONUP,0,MAKELPARAM(work_area.x,work_area.y),handled);
        const auto released=host.state_.items[0].loose_pos;
        check(released.x==work_area.x && released.y==work_area.y,"release outside tile uses final pointer");
        for (bool grid : {false,true}) {
            const model::RectI work{0,0,1280,720};
            const auto size=model::DesktopIconSize::Medium;
            const auto cell=model::LooseCellMetrics(size);
            std::vector<model::DesktopItem> files(2);
            files[0].manual_loose_pos=true; files[0].loose_pos={work.right()-cell.x,work.bottom()-cell.y};
            files[1].native_pos=files[0].loose_pos;
            model::SettleLooseIcons(files,{},work,{},size,true,grid);
            const auto rect=[&](int n){return model::RectI{files[n].loose_pos.x,files[n].loose_pos.y,cell.x,cell.y};};
            check(rect(0).right()==work.right()&&rect(0).bottom()==work.bottom()&&!rect(0).intersects(rect(1)),
                  "edge and legacy cells cannot overlap");
            const auto blocked=rect(0);
            model::SettleLooseIcons(files,{},work,blocked,size,true,grid);
            check(!rect(0).intersects(blocked)&&!rect(1).intersects(blocked)&&!rect(0).intersects(rect(1)),
                  "occupied corner falls back to free space");
        }
        std::printf("Drag contract: 3 original + %d icon edge/reload cases, %d failures\n",cases,failed);
        return failed?1:0;
    }
};
}
int main() {
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    const int result=DesktopDragHostTestPeer::Run();
    CoUninitialize();
    return result;
}
