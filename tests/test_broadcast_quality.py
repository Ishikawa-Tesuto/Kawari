import pathlib
import subprocess
import tempfile
import unittest

ROOT=pathlib.Path(__file__).resolve().parents[1]
SOURCE=(ROOT/'native/studio_broadcast.cpp').read_text()

class BroadcastQuality(unittest.TestCase):
    def test_actual_aspect_fit_cpp(self):
        # Compile the actual geometry routine without requiring Vulkan headers.
        a=SOURCE.index('struct Fit {'); b=SOURCE.index('struct FrameIntervals',a)
        program='#include <algorithm>\n#include <cstdint>\n#include <cassert>\n'+SOURCE[a:b]+'''
int main() {
    auto a=aspect_fit(1920,1080,1920,1080); assert(a.w==1920 && a.h==1080 && a.x==0 && a.y==0);
    auto b=aspect_fit(800,600,1920,1080); assert(b.w==1440 && b.h==1080 && b.x==240 && b.y==0);
    auto c=aspect_fit(1080,1920,1920,1080); assert(c.w==607 && c.h==1080 && c.x==656 && c.y==0);
    auto d=aspect_fit(3840,2160,1920,1080); assert(d.w==1920 && d.h==1080);
    auto e=aspect_fit(1920,1080,1080,1920); assert(e.w==1080 && e.h==607 && e.y==656);
    auto f=aspect_fit(320,7680,7680,320); assert(f.w>=1 && f.h==320);
    auto g=aspect_fit(7680,320,320,7680); assert(g.w==320 && g.h>=1);
}
'''
        with tempfile.TemporaryDirectory() as t:
            p=pathlib.Path(t); (p/'test.cpp').write_text(program)
            subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True)
    def test_queued_frame_intervals_cpp(self):
        a=SOURCE.index('struct FrameIntervals {')
        b=SOURCE.index('FrameIntervals intervals;',a)
        program=r'''
#include <algorithm>
#include <cassert>
#include <chrono>
#include <vector>
using Clock = std::chrono::steady_clock;
'''+SOURCE[a:b]+r'''
int main() {
    FrameIntervals sample;
    auto now=Clock::time_point{}+std::chrono::seconds(1);
    sample.record(now);
    assert(sample.milliseconds.empty());
    for(int i=100; i>0; --i) {
        now+=std::chrono::milliseconds(i);
        sample.record(now);
    }
    std::sort(sample.milliseconds.begin(),sample.milliseconds.end());
    assert(sample.percentile(50)==50.);
    assert(sample.percentile(95)==95.);
    assert(sample.percentile(99)==99.);

    // The gap since the last accepted frame still counts across reporting windows.
    sample.milliseconds.clear();
    sample.record(now+std::chrono::milliseconds(200));
    assert(sample.milliseconds.size()==1);
    assert(sample.percentile(99)==200.);
}
'''
        with tempfile.TemporaryDirectory() as t:
            p=pathlib.Path(t); (p/'test.cpp').write_text(program)
            subprocess.run(['c++','-std=c++11','-Wall','-Wextra','-Werror',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True)
    def test_no_srgb_blit(self):
        calls=[line for line in SOURCE.splitlines() if 'vkCmdBlitImage(' in line]
        self.assertEqual(len(calls),1)
        self.assertIn('resize_image',calls[0]); self.assertNotIn(',dest,',calls[0])
        self.assertIn('vkCmdCopyImage(cmd,copy_source',SOURCE)
        self.assertIn('resize_filter = VK_FILTER_LINEAR',SOURCE)
    def test_fixed_size_scratch(self):
        self.assertIn('ensure_resize_image(dw,dh,dst_unorm)',SOURCE)
        self.assertIn('resize_w==w && resize_h==h && resize_format==format',SOURCE)
        self.assertIn('destroy_resize_image();',SOURCE[SOURCE.index('void broadcast_shutdown()'):])
    def test_transfer_slots_reuse_only_after_completion(self):
        slots=SOURCE[SOURCE.index('struct TransferSlot {'):SOURCE.index('// A reusable device-local')]
        checks=SOURCE[SOURCE.index('TransferSlot* available_transfer()'):SOURCE.index('uint32_t setting(')]
        program=r'''
#include <algorithm>
#include <array>
#include <cassert>
using VkCommandBuffer=int;
using VkFence=int;
using VkImage=int;
constexpr int VK_NULL_HANDLE=0, VK_SUCCESS=0, VK_NOT_READY=1;
const int dev=1;
std::array<int, 4> status{};
int vkGetFenceStatus(int, VkFence fence) { return status.at(fence); }
void vkcheck(int result, const char*) { assert(result==VK_SUCCESS); }
'''+slots+checks+r'''
int main() {
    assert(available_transfer()==&transfers[0]);
    assert(!transfers_pending());
    for(unsigned i=0;i<transfers.size();++i) {
        auto* slot=available_transfer();
        assert(slot==&transfers[i]);
        slot->completed=int(i)+1;
        slot->destination=int(i)+10;
        status[slot->completed]=VK_NOT_READY;
        assert(busy_destination(slot->destination));
    }
    assert(available_transfer()==nullptr);
    assert(transfers_pending());
    status[2]=VK_SUCCESS;
    assert(available_transfer()==&transfers[1]);
    assert(!busy_destination(11));
    assert(busy_destination(10) && busy_destination(12));
    status[1]=status[3]=VK_SUCCESS;
    assert(available_transfer()==&transfers[0]);
    assert(!transfers_pending());
}
'''
        with tempfile.TemporaryDirectory() as t:
            p=pathlib.Path(t); (p/'test.cpp').write_text(program)
            subprocess.run(['c++','-std=c++11','-Wall','-Wextra','-Werror',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True)
    def test_frame_path_submits_and_enqueues_without_waiting_for_queue(self):
        frame=SOURCE[SOURCE.index('void broadcast_frame('):SOURCE.index('void broadcast_wait_transfers()')]
        self.assertNotIn('vkQueueWaitIdle',frame)
        self.assertNotIn('vkWaitForFences',frame)
        self.assertLess(frame.index('available_transfer()'),frame.index('funnel_stream_dequeue'))
        self.assertLess(frame.index('busy_destination(dest)'),frame.index('funnel_buffer_get_vk_semaphores'))
        self.assertLess(frame.index('vkQueueSubmit(queue,1,&submit,fence)'),frame.index('vkQueueSubmit(queue,0,nullptr,slot->completed)'))
        self.assertLess(frame.index('vkQueueSubmit(queue,0,nullptr,slot->completed)'),frame.index('funnel_stream_enqueue'))
    def test_diagnostics(self):
        self.assertIn('source %ux%u -> content %ux%u -> stream %ux%u',SOURCE)
        self.assertIn('UPSCALING:',SOURCE)
        self.assertIn('exact byte copy',SOURCE)
if __name__=='__main__': unittest.main()
