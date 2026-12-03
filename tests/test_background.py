import os
import pathlib
import subprocess
import tempfile
import unittest
ROOT=pathlib.Path(__file__).resolve().parents[1]
class Background(unittest.TestCase):
    def test_cpp_background_state(self):
        source=r'''
#include "studio_background.hpp"
#include <cassert>
int main(int argc,char** argv){
    using namespace studio;
    assert(argc==2);
    unsetenv("STUDIO_NO_PREVIEW"); assert(!no_preview_requested());
    setenv("STUDIO_NO_PREVIEW","1",1); assert(no_preview_requested());
    assert(can_preview(false,true,false,800,600));
    assert(!can_preview(true,true,false,800,600));
    assert(!can_preview(false,false,false,800,600));
    assert(!can_preview(false,true,true,800,600));
    assert(!can_preview(false,true,false,0,600));
    assert(!can_preview(false,true,false,800,0));
    setenv("STUDIO_PAUSE_UNFOCUSED_PREVIEW","1",1);
    assert(pause_unfocused_preview());
    assert(!can_preview(false,true,false,800,600,false,pause_unfocused_preview()));
    assert(can_preview(false,true,false,800,600,true,pause_unfocused_preview()));
    pause_unfocused_preview()=false;
    assert(can_preview(false,true,false,800,600,false,pause_unfocused_preview()));
    assert(!can_preview(true,true,false,800,600,true,pause_unfocused_preview()));
    assert(!background_frame()); assert(effective_render_fps(0)==0);
    set_background_frame(true); assert(background_frame());
    assert(effective_render_fps(0)==std::atoi(argv[1]));
    assert(effective_render_fps(30)==30);
    assert(effective_render_fps(60)==60);
    assert(effective_render_fps(120)==120);
    assert(effective_render_fps(144)==144);
    set_background_frame(false); assert(!background_frame()); assert(effective_render_fps(0)==0);
    install_stop_signals(); assert(!stop_requested());
    std::raise(SIGINT); assert(stop_requested());
    install_stop_signals(); assert(!stop_requested());
    std::raise(SIGTERM); assert(stop_requested());
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            p=pathlib.Path(tmp); (p/'test.cpp').write_text(source)
            subprocess.run(['c++','-std=c++11','-Wall','-Wextra','-Werror','-I',str(ROOT/'native'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
            for requested,expected in [(None,60),('30',30),('60',60),('120',120),('144',144),
                                       ('0',60),('145',60),('120junk',60)]:
                env=os.environ.copy()
                env.pop('STUDIO_BROADCAST_FPS',None)
                if requested is not None:
                    env['STUDIO_BROADCAST_FPS']=requested
                with self.subTest(requested=requested):
                    subprocess.run([str(p/'test'),str(expected)],env=env,check=True)
    def test_build_tracks_background_header(self):
        for file in ['scripts/build.sh','scripts/source-id.sh','scripts/patch_sdk.py']:
            self.assertIn('studio_background.hpp',(ROOT/file).read_text())
    def test_launcher_sets_environment(self):
        s=(ROOT/'legacy/viewer.rs').read_text()
        self.assertIn('opts.no_preview=true; opts.broadcast=true; opts.offscreen=true;',s)
        self.assertIn('.env("STUDIO_NO_PREVIEW",if opts.no_preview {"1"} else {"0"})',s)
if __name__=='__main__': unittest.main()
