// SPDX-License-Identifier: GPL-3.0-or-later
// Developer-only owner thread adapter for recomp-qa-panel. The shared
// diagnostics library owns the loopback socket, endpoint and JSON protocol.
  RecompReviewServer* review=nullptr;
  bool preparing=false,prepared=false,prepare_failed=false,review_routed=false,review_snapshot=false;
  uint64_t review_cycle=0,review_field=0,review_scanout=0;
  std::string review_build;
  static bool review_error(char* error,size_t size,const char* message) {
    if(size)std::snprintf(error,size,"%s",message);
    return false;
  }
  void start_review() {
    RecompReviewConfig cfg{};
    cfg.engine="wiillr";cfg.user=this;
    cfg.prepare="at_launch";cfg.restart="relaunch";
    const char* identity=std::getenv("WIILLR_REVIEW_BUILD");
    if(!identity || !gx->scripted_input || !gx->host_review)
      throw std::runtime_error("review requires a bound build, input route and launcher");
    review_build=identity;cfg.build_json=review_build.c_str();
    cfg.prepare_case=[](void* p,const char*,const char*,const char* args,char* error,size_t size) {
      auto& c=*static_cast<WiiControl*>(p);
      uint64_t title=0;
      if(recomp_review_json_uint64(args,"title",&title)!=1 || title!=c.gx->title)
        return review_error(error,size,"Invalid review title");
      // A development driver can prepare a live scenario through the
      // loopback controls. Keep the window hidden until its validated
      // field and current VI buffer agree, as for a recording.
      uint64_t routed=0;
      if(recomp_review_json_uint64(args,"routed",&routed)==1 && routed==1) {
        if(!c.server || !c.paused)
          return review_error(error,size,"Scene preparation requires paused controls");
        c.preparing=true;c.review_routed=true;
        return true;
      }
      if(recomp_review_json_uint64(args,"field",&c.review_field)!=1 || !c.review_field ||
         recomp_review_json_uint64(args,"scanout",&c.review_scanout)!=1 ||
         recomp_review_json_uint64(args,"until",&c.review_cycle)!=1 || !c.review_cycle)
        return review_error(error,size,"Invalid title or input destination");
      // This callback runs during control creation, before the machine
      // owner loads the state. Validate it at the first paused poll.
      const char* state=std::getenv("WIILLR_REVIEW_STATE");
      if(state && *state){
        c.review_snapshot=true;
        c.preparing=true;c.stop_at=0;return c.set_paused(true);
      }
      if(c.review_cycle<=c.cpu->cycles)return review_error(error,size,"Input destination already passed");
      c.start_interval();
      if(!c.set_paused(false))return review_error(error,size,"Could not start the audio device");
      c.preparing=true;c.stop_at=c.review_cycle;
      return true;
    };
    cfg.status=[](void* p,RecompReviewStatus* out) {
      const auto& c=*static_cast<WiiControl*>(p);
      out->phase=c.quit?"exited":c.preparing?"preparing":c.prepared?"ready":c.paused?"paused":"running";
      out->scene=c.prepare_failed?"failed":c.preparing?"pending":"route_done";
      out->scripted_input=c.gx->scripted_input;out->frame=c.machine->fields;out->paused=c.paused;
    };
    cfg.pause=[](void* p,char* error,size_t size) {
      auto& c=*static_cast<WiiControl*>(p);
      if(c.preparing)return review_error(error,size,"The opening is still being prepared");
      if(!c.set_paused(true))return review_error(error,size,"Could not pause the audio device");
      c.stop_at=0;return true;
    };
    cfg.resume=[](void* p,char* error,size_t size) {
      auto& c=*static_cast<WiiControl*>(p);
      if(c.preparing || c.prepare_failed || c.gx->scripted_input)
        return review_error(error,size,"The scene is not ready");
      if(c.paused)c.start_interval();
      if(!c.set_paused(false))return review_error(error,size,"Could not resume the audio device");
      c.prepared=false;return true;
    };
    cfg.capture_png=[](void* p,const char* path,const char*,char* error,size_t size) {
      auto& c=*static_cast<WiiControl*>(p);
      if(c.preparing)return review_error(error,size,"The opening is still being prepared");
      try {
        u32 w=0,h=0;
        std::vector<u8> pixels;
        c.capture_display(w,h,pixels,16777216);
        return recomp_review_write_png_rgba(path,w,h,pixels.data(),size_t(w)*4,error,size);
      } catch(const std::exception& e) {
        return review_error(error,size,e.what());
      }
    };
    cfg.request_quit=[](void* p) {
      auto& c=*static_cast<WiiControl*>(p);c.quit=true;c.paused=false;
    };
    char error[512]{};
    if(!recomp_review_prepare_from_env(&cfg,error,sizeof error) || !preparing)
      throw std::runtime_error(*error?error:"Missing review route");
    review=recomp_review_create_from_env(&cfg,error,sizeof error);
    if(!review)throw std::runtime_error(*error?error:"Review listener unavailable");
  }
  void poll_review() {
    if(preparing && !review_routed && paused && (review_snapshot || cpu->cycles>=review_cycle)) {
      preparing=false;
      // Validate the actual VI source before exposing the window. The
      // counter alone cannot distinguish an unexpected menu or dialog.
      bool matched=false;
      const bool restored=!review_snapshot ||
          (gx->state_result==1 && cpu->cycles==review_cycle);
      if(restored && machine->fields==review_field && gx->scanout_width && !input->buttons) {
        try {
          const auto frame=scanout();
          matched=gcn_aot_fnv1a64(frame.bytes,frame.size)==review_scanout;
        } catch(const std::exception& e) {
          std::fprintf(stderr,"review scanout unavailable: %s\n",e.what());
        }
      }
      const char* hidden=std::getenv("WIILLR_REVIEW_HIDDEN");
      const bool show=!(hidden && std::string_view(hidden)=="1");
      if(!matched || !gx->host_review(gx->host_input_user,show,show?100:0)) {
        std::fprintf(stderr,"review: %s (restore=%d, field=%llu, buttons=%x)\n",
                     matched?"window handoff failed":"opening scene mismatch",int(restored),
                     (unsigned long long)machine->fields,unsigned(input->buttons));
        prepare_failed=true;
      } else {
        *input_pending=false;gx->scripted_input=false;gx->input_sent=false;
        prepared=true;
      }
    }
    recomp_review_poll(review);
  }
