"""Bounded production MMR queue under long processing stalls and session resets."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
@unittest.skipUnless(shutil.which('c++'),'requires native C++')
class MmrIngressTests(unittest.TestCase):
    def test_slow_afe_saturation_age_epochs_and_mmr_order(self):
        source=r'''
#include "audio/mmr_ingress.h"
#include <cassert>
#include <array>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <iostream>
using audio_ingress::Queue;
static std::array<int16_t,480> Pcm(int n){std::array<int16_t,480> a;for(int i=0;i<160;++i){a[3*i]=n;a[3*i+1]=-n;a[3*i+2]=1000+n;}return a;}
static void Check(const Queue::Block& b){auto a=Pcm(b.metadata.sequence);assert(a==b.pcm);assert(b.metadata.end_us==b.metadata.sequence*10000);}
int main(){
 for(int stall_us:{70800,125000,300000}){
   Queue q; Queue::Block b;
   int blocks=stall_us/10000;
   // DMA/capture continues at 10 ms while ESP-SR is unavailable.
   for(int n=1;n<=blocks;++n){auto a=Pcm(n);assert(q.Push(a.data(),480,{n*10000,unsigned(n),true},n*10000));assert(q.Snapshot().depth<=12);}
   int first=blocks>12?blocks-11:1;
   assert(q.Snapshot().dropped==unsigned(blocks>12?blocks-12:0));
   for(int n=first;n<=blocks;++n){assert(q.Pop(b,stall_us));Check(b);assert(b.metadata.sequence==unsigned(n));}
   assert(!q.Pop(b,stall_us));
   assert(q.Snapshot().max_age_us==unsigned(stall_us-first*10000));
   std::cout << "stall_us=" << stall_us << " capture_blocks=" << blocks << " qmax=" << q.Snapshot().high_water << " drop=" << q.Snapshot().dropped << " max_age_us=" << q.Snapshot().max_age_us << "\n";
 }
 Queue q;Queue::Block b;auto a=Pcm(1);
 assert(q.Push(a.data(),480,{10000,1,true},10000));assert(q.Pop(b,10000));auto token=b.generation;
 q.Reset(15000);assert(!q.Current(token));assert(!q.Fresh(b,15000));
 assert(!q.Push(a.data(),480,{10000,1,true},20000)); // in-flight pre-cancel capture
 assert(!q.Push(a.data(),479,{20000,2,true},20000));
 assert(!q.Push(a.data(),480,{30000,3,true},20000)); // future timestamp
 a=Pcm(2);assert(q.Push(a.data(),480,{20000,2,true},20000));
 assert(!q.Pop(b,200001));assert(q.Snapshot().expired==1);
 for(int n=30;n<130;++n){a=Pcm(n);assert(q.Push(a.data(),480,{n*10000,unsigned(n),true},n*10000));assert(q.Snapshot().depth<=12);}
 assert(q.Snapshot().high_water==12);q.Reset(1300000);assert(q.Snapshot().depth==0);
 assert(!q.Pop(b,1300000));
 // Real producer/consumer concurrency: a held backend never owns the queue lock.
 Queue shared;std::mutex lock;std::condition_variable cv;bool blocked=false,released=false;
 std::thread worker([&]{std::unique_lock lk(lock);blocked=true;cv.notify_all();cv.wait(lk,[&]{return released;});});
 {std::unique_lock lk(lock);cv.wait(lk,[&]{return blocked;});}
 for(int n=1;n<=8;++n){a=Pcm(n);std::lock_guard lk(lock);assert(shared.Push(a.data(),480,{n*10000,unsigned(n),true},n*10000));}
 {std::lock_guard lk(lock);released=true;}cv.notify_all();worker.join();
 assert(shared.Snapshot().accepted==8 && shared.Snapshot().dropped==0);
}
'''
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'test.cc').write_text(source)
            subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-pthread','-fsanitize=undefined','-fno-sanitize-recover=undefined','-I',str(ROOT/'main'),str(p/'test.cc'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True,timeout=10)
