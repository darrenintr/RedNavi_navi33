// SPDX-License-Identifier: BSD-3-Clause
// Included by the command lifecycle test. No live scanout, display lease or client windows.
static void test_composite_bins(void) {
    RNCompositeTotals before = rn_comp_snapshot();
    RNCompositeSample s = {.path=RN_COMP_CLIENT, .host=2, .readback=3, .preBody=14,
        .imports=29, .encode=32, .batch={.submit_ns=100, .fence_ns=400, .waits=2}, .publish=90};
    rn_comp_note(NULL, NO, YES, NO, 9);
    rn_comp_note(NULL, YES, NO, NO, 9);
    rn_comp_note(NULL, YES, YES, YES, 9);
    rn_comp_note(&s, YES, YES, NO, 10000000);
    s.path = RN_COMP_OTHER;
    s.host = s.readback = 0;
    rn_comp_note(&s, YES, YES, NO, 5000000);
    dispatch_apply(128, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t i) {
        RNCompositeSample c = {.path=RN_COMP_FRAME, .host=(uint32_t)(i%4)};
        rn_comp_note(&c, YES, YES, NO, 4999999);
    });
    RNCompositeTotals after = rn_comp_snapshot();
    assert(after.duplicate == before.duplicate+1 && after.early == before.early+1 && after.failed == before.failed+1);
    for (unsigned i=0; i<4; ++i) {
        const RNCompositeBin *a = &after.bin[RN_COMP_FRAME][i], *b = &before.bin[RN_COMP_FRAME][i];
        assert(a->calls-b->calls == 32 && a->wait-b->wait == 32*4999999 && a->host-b->host == 32*i && a->over5 == b->over5);
    }
    RNCompositeBin *c = &after.bin[RN_COMP_CLIENT][3];
    assert(c->calls == 1 && c->over5 == 1 && c->over10 == 1 && c->host == 2 && c->readback == 3 &&
           c->preBody == 14 && c->imports == 29 && c->encode == 32 && c->submit == 100 && c->fence == 400 &&
           c->waits == 2 && c->publish == 90 && after.bin[RN_COMP_OTHER][0].over10 == 0 && after.bin[RN_COMP_OTHER][0].over5 == 1);
    char buf[768], small[7];
    memset(c, 0xff, sizeof(*c));
    assert(rn_comp_format(buf, sizeof(buf), RN_COMP_CLIENT, 3, c) < sizeof(buf)-1 &&
           strstr(buf,"outputs=3plus") && strstr(buf,"ge10ms=18446744073709551615"));
    assert(rn_comp_format(small, sizeof(small), 0, 0, c) == sizeof(small)-1 && !small[sizeof(small)-1]);
    assert(rn_comp_format_detail(buf, sizeof(buf), RN_COMP_CLIENT, 3, c) < sizeof(buf)-1 &&
           strstr(buf,"outputs=3plus") && strstr(buf,"draws=18446744073709551615"));
    assert(rn_comp_format_detail(small, sizeof(small), 0, 0, c) == sizeof(small)-1 && !small[sizeof(small)-1]);
    RNCompositeSample multi = {.path=RN_COMP_OTHER, .host=1, .readback=1, .boundary=800,
        .detail={.passes=3, .draws=48, .hostBytes=8294400, .readbackBytes=4147200, .render=300, .vkPass=250}};
    rn_comp_note(&multi, YES, YES, NO, 832);
    rn_comp_note(&multi, YES, YES, NO, 795);
    RNCompositeDetail d = rn_comp_snapshot().bin[RN_COMP_OTHER][2].detail;
    assert(d.passes==6 && d.draws==96 && d.hostBytes==16588800 && d.readbackBytes==8294400 &&
           d.render==600 && d.vkPass==500 && d.tail==32 && d.excess==5);
    assert(rn_comp_format_split(buf, sizeof(buf), RN_COMP_CLIENT, 3, c) < sizeof(buf)-1 &&
           strstr(buf, "later_ns=18446744073709551615"));
    assert(rn_comp_format_dma(buf, sizeof(buf), RN_COMP_CLIENT, 3, c) < sizeof(buf)-1 &&
           strstr(buf, "def_fallback=18446744073709551615"));
    assert(rn_comp_format_split(small, sizeof(small), 0, 0, c) == sizeof(small)-1 && !small[sizeof(small)-1]);
    assert(rn_comp_format_dma(small, sizeof(small), 0, 0, c) == sizeof(small)-1 && !small[sizeof(small)-1]);
    assert(rn_comp_cut_reason([RNEventOp new], YES) == RN_CUT_EVENT);
    assert(rn_comp_cut_reason([RNFenceOp new], YES) == RN_CUT_FENCE);
    assert(rn_comp_cut_reason([RNICBBlit new], YES) == RN_CUT_ICB);
    assert(rn_comp_cut_reason([RNICBRangeRead new], YES) == RN_CUT_ICB);
    assert(rn_comp_cut_reason([RNSurfaceSync new], YES) == RN_CUT_ALIAS);
    assert(rn_comp_cut_reason([RNRenderPass new], NO) == RN_CUT_LIMIT);
    assert(rn_comp_cut_reason(nil, NO) == RN_CUT_FALLBACK);
    RNCompositeSample cuts = {.start=1, .path=RN_COMP_OTHER, .host=1};
    for (unsigned i=0; i<=RN_CUT_COUNT; ++i) {
        RNCompositeBatchSpan span = rn_comp_batch_begin(&cuts);
        rn_comp_batch_end(&cuts, span); // empty batch: do not consume the preceding cause
        ++cuts.batch.waits;
        rn_comp_batch_end(&cuts, span);
        cuts.lastCut = i % RN_CUT_COUNT;
    }
    cuts.flow.dma.waits = 2;
    cuts.flow.noDefer = 1;
    cuts.flow.vram = 1;
    rn_comp_note(&cuts, YES, YES, NO, 10000000);
    const RNCompositeBin flowBin = rn_comp_snapshot().bin[RN_COMP_OTHER][1];
    for (unsigned i=0; i<RN_CUT_COUNT; ++i) assert(flowBin.flow.cuts[i]==1);
    assert(flowBin.splitCalls==1 && flowBin.splitSlow==1 && flowBin.dmaCalls==1 && flowBin.dmaSlow==1 &&
           flowBin.bothCalls==1 && flowBin.bothSlow==1 && flowBin.flow.noDefer==1 && flowBin.flow.vram==1 &&
           flowBin.flow.dma.waits==2);
    puts("composite bins: PASS (concurrency, boundaries, exclusions, cut reasons, DMA, complete output)");
}

// Three identical full-size draws per command. Only the backing of the input and
// how many of the three targets are IOSurfaces change. Raw input stays alive
// until all users have completed. The simulated caller tag selects counters only.
// The stages mode keeps the same three targets and total rendered area, varying
// only which get published. The overlay branch does not sample the small bound
// textures. These exercise binding and client synchronization, not texture fetch.
// Three full-size publications. Change only the signal between passes 2/3,
// the image roots sampled in pass 3, and whether that target preserves a strip.
static void composite_split_pass(id<MTLRenderCommandEncoder> enc,
                                 id<MTLTexture> client, id<MTLTexture> first, id<MTLTexture> second,
                                 unsigned j, unsigned value, BOOL load, unsigned w, unsigned h) {
    [enc setFragmentTexture:j==2 ? first : client atIndex:0];
    [enc setFragmentTexture:j==2 ? second : client atIndex:1];
    const float v = j==2 ? 0 : value/255.f;
    const float args[12] = {0,128,1.f/255.f,1.f/255.f, 1,1,0,1, v,v,v,j==2 ? 0.f : 1.f};
    [enc setFragmentBytes:args length:sizeof(args) atIndex:2];
    if (j==2 && load) [enc setScissorRect:(MTLScissorRect){0,0,w-1,h}];
}

static int composite_main(const char *dir, BOOL hardware, BOOL timing, BOOL stages, BOOL split) {
    @autoreleasepool {
        alarm(90);
        setenv("RN_METAL_COMPUTE", "1", 1);
        setenv("RN_MTL_DCN_DIRECT", "0", 1);
        setenv("RN_MTL_GPU_SURFACE_SHARE", "0", 1);
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        id<MTLDevice> device = rn_test_metal3_device();
        rn_vk *vk = rn_vk_shared();
        assert(device && vk && rn_async_frames_enabled() && !rn_scanout_handoff_enabled() && !rn_pipe_handoff_enabled());
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const BOOL report = rn_diag_report_interval(NULL) != 0;
        const BOOL gpu = hardware && rn_env_flags()->gpuWriteback;
        if (split) {
            assert(hardware && gpu && rn_env_flags()->iosurfaceRwImport && !rn_env_flags()->disableRenderBatch);
            assert(getenv("RN_MTL_IOSURFACE_HOST_IMPORT") && !strcmp(getenv("RN_MTL_IOSURFACE_HOST_IMPORT"), "1"));
            timing = YES;
        }
        const unsigned w = hardware ? 1920 : 320, h = hardware ? 1080 : 240, row = w*4, pitch = row+64;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        const unsigned heights[3] = {h, stages ? h/2 : h, stages ? h/2 : h};
        IOSurfaceRef io[3];
        id<MTLTexture> dest[3], local[3];
        for (unsigned i=0; i<3; i++) {
            desc.height = heights[i];
            io[i] = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(w), (id)kIOSurfaceHeight:@(heights[i]),
                (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@(pitch), (id)kIOSurfacePixelFormat:@((uint32_t)'BGRA')});
            assert(io[i] && IOSurfaceGetBytesPerRow(io[i]) == pitch && !IOSurfaceLock(io[i],0,NULL));
            memset(IOSurfaceGetBaseAddress(io[i]),0xa5,heights[i]*pitch);
            assert(!IOSurfaceUnlock(io[i],0,NULL));
            desc.storageMode = MTLStorageModeShared;
            dest[i] = [device newTextureWithDescriptor:desc iosurface:io[i] plane:0];
            desc.storageMode = MTLStorageModePrivate;
            local[i] = [device newTextureWithDescriptor:desc];
            assert(dest[i] && local[i]);
        }
        desc.height = h;
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> resident = [device newTextureWithDescriptor:desc];
        desc.storageMode = MTLStorageModeShared;
        NSMutableData *backing = [NSMutableData dataWithLength:row*h];
        uint8_t *bytes = backing.mutableBytes;
        memset(bytes,179,row*h);
        [resident replaceRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0 withBytes:bytes bytesPerRow:row];
        id<MTLTexture> client = (id)rn_texture_over_bytes(device,desc,bytes,row*h,0,row,^(void *base, NSUInteger size) {
            assert(base == backing.mutableBytes && size == backing.length);
        });
        assert(resident && client);
        id<MTLTexture> aliases[2] = {nil,nil};
        if (split) for (unsigned j=0; j<2; ++j) {
            RedNaviMTLTexture *a = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:io[j] plane:0];
            RedNaviMTLTexture *b = (id)dest[j];
            assert(a && a->surfId==b->surfId && rn_vk_surface_image_id(a->img) && rn_vk_surface_image_id(b->img) &&
                   rn_vk_surface_image_id(a->img)!=rn_vk_surface_image_id(b->img));
            aliases[j] = (id)a;
        }
        id<MTLTexture> small[48];
        if (stages || split) {
            assert(hardware);
            desc.width = desc.height = 64;
            for (unsigned j=0; j<(split ? 1 : 48); ++j) {
                NSMutableData *storage = [NSMutableData dataWithLength:64*64*4];
                memset(storage.mutableBytes, j+1, storage.length);
                small[j] = (id)rn_texture_over_bytes(device,desc,storage.mutableBytes,storage.length,0,256,
                    ^(void *base, NSUInteger size) { assert(base == storage.mutableBytes && size == storage.length); });
                assert(small[j]);
            }
        }
        RedNaviMTLRenderPipelineState *pso = test_color_pipeline(device);
        const unsigned blocks = timing ? 4 : 1, warm = timing ? 6 : 0, samples = timing ? 40 : 2;
        // Half, full, two halves, full + half, full + both halves.
        const unsigned masks[] = {2, 1, 6, 3, 7};
        const unsigned cases = split ? 8 : stages ? 15 : 9;
        RNDiagCaller *caller = rn_diag_caller(RN_DIAG_CALLER_COMPOSITE);
        unsigned checks = 0;
        for (unsigned block=0; block<blocks; ++block) for (unsigned k=0; k<cases; ++k) {
            const unsigned mode = ((block&1 ? cases-1-k : k)+(cases/2)*(block/2))%cases;
            const BOOL signal = split && (mode&1), alias = split && (mode&2), load = split && (mode&4);
            const unsigned src = (split || stages) ? 1 : mode%3;
            const unsigned mask = split ? 7 : stages ? masks[mode/3] : (1u << (mode/3+1))-1;
            const unsigned n = __builtin_popcount(mask);
            const unsigned stripes = stages && mode%3 ? 16 : 1;
            const unsigned roots = stages && mode%3==2 ? 48 : 1;
            uint64_t activeBytes = 0;
            for (unsigned j=0; j<3; ++j) if (mask & (1u<<j)) activeBytes += row*heights[j];
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            const uint64_t period = 10000000ull * tb.denom / tb.numer;
            uint64_t next = mach_absolute_time();
            for (unsigned i=0; i<warm+samples; i++) @autoreleasepool {
                if (timing) {
                    mach_wait_until(next);
                    const uint64_t now = mach_absolute_time();
                    next = (now-next >= period ? now : next) + period;
                }
                const unsigned level = src==2 && !(i&1) ? 155 : 179;
                if (src==2 || (src==1 && !i)) memset(bytes,level,row*h);
                const unsigned edge = 5 + (i&1)*11;
                const float params[12] = {0, edge, 0, 1.f/255.f, 1, 1, 0, 1};
                const unsigned luma = (i&1) ? 87 : 149, chroma = (i&1) ? 131 : 122;
                const unsigned colors[] = {luma, chroma, luma+chroma-128};
                const uint8_t oldPixel = 0x31+(i&1);
                if (load) {
                    assert(!IOSurfaceLock(io[2],0,NULL));
                    uint8_t *old = IOSurfaceGetBaseAddress(io[2]);
                    for (unsigned y=0; y<h; ++y) memset(old+y*pitch,oldPixel,row);
                    assert(!IOSurfaceUnlock(io[2],0,NULL));
                }
                RedNaviMTLCommandBuffer *cb = (id)[queue commandBuffer];
                uint32_t seeds[3];
                for (unsigned j=0; j<3; j++) {
                    if (signal && j==2) [cb encodeSignalEvent:[device newEvent] value:1];
                    seeds[j] = IOSurfaceGetSeed(io[j]);
                    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    pass.colorAttachments[0].texture = (mask & (1u<<j)) ? dest[j] : local[j];
                    pass.colorAttachments[0].loadAction = (j==2 && load) ? MTLLoadActionLoad : MTLLoadActionClear;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
                    assert(enc);
                    [enc setRenderPipelineState:(id)pso];
                    [enc setViewport:(MTLViewport){0,-3.0*heights[j],4*w,4*heights[j],0,1}];
                    for (unsigned stripe=0; stripe<stripes; ++stripe) {
                        if (!split) {
                            id<MTLTexture> input = stages ? small[(j*stripes+stripe)%roots] : (src ? client : resident);
                            [enc setFragmentTexture:input atIndex:0];
                            [enc setFragmentTexture:input atIndex:1];
                        }
                        if (split) {
                            composite_split_pass(enc,small[0],alias ? aliases[0] : dest[0],alias ? aliases[1] : dest[1],
                                                 j,colors[j],load,w,h);
                        } else if (stages) {
                            const float v = (level-edge+stripe+j)/255.f;
                            const float overlay[12] = {[8]=v, v, v, 1};
                            [enc setFragmentBytes:overlay length:sizeof(overlay) atIndex:2];
                            [enc setScissorRect:(MTLScissorRect){stripe*(w/stripes),0,w/stripes,heights[j]}];
                        } else [enc setFragmentBytes:params length:sizeof(params) atIndex:2];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [enc endEncoding];
                }
                const uint64_t finalBefore = atomic_load(&caller->exports[RN_EXPORT_HOST]);
                RNCompositeTotals before = rn_comp_snapshot();
                const uint64_t serial = rn_vk_submitted_serial(vk);
                pipeTestSite = "MetalContext5Flush";
                const uint64_t t0 = rn_comp_now();
                [cb commitAndWaitUntilSubmitted];
                const uint64_t elapsed = rn_comp_now()-t0;
                pipeTestSite = NULL;
                assert(cb.status == MTLCommandBufferStatusCompleted && cb->diagCaller == RN_DIAG_CALLER_COMPOSITE);
                RNCompositeSample s = cb->compositeSample;
                RNCompositeTotals after = rn_comp_snapshot();
                const unsigned path = src ? RN_COMP_CLIENT : RN_COMP_FRAME;
                const RNCompositeBin *a = &after.bin[path][n], *b = &before.bin[path][n];
                const uint64_t wall = a->wait-b->wait;
                const uint64_t submits = rn_vk_submitted_serial(vk)-serial;
                const RNCompositeDetail *d = &s.detail;
                const uint64_t tail = a->detail.tail - b->detail.tail;
                if (report) {
                    assert(s.start && s.path == path && a->calls == b->calls+1 && s.batch.waits && s.preBody);
                    assert(s.clientReads == (src ? roots : 0u) && s.clientSync <= s.imports);
                    assert(s.host == (gpu ? n : 0) && s.readback == (gpu ? 0 : n));
                    assert(a->host-b->host == s.host && a->readback-b->readback == s.readback && a->fence-b->fence == s.batch.fence_ns);
                    assert(wall <= elapsed && wall >= s.preBody+s.imports+s.encode+s.publish+s.deferred);
                    assert(d->hostBytes == (gpu ? activeBytes : 0) && d->readbackBytes == (gpu ? 0 : activeBytes));
                    assert(d->passes==3 && d->draws==3*stripes && d->vkPass<=d->render && d->render && d->begin);
                    assert(a->detail.draws-b->detail.draws==d->draws && a->detail.hostBytes-b->detail.hostBytes==d->hostBytes &&
                           a->detail.readbackBytes-b->detail.readbackBytes==d->readbackBytes);
                    const uint64_t old = s.preBody+s.imports+s.encode+s.publish+s.deferred+s.batch.submit_ns+s.batch.fence_ns;
                    const uint64_t extra = d->setup+d->prewarm+d->begin+d->render+d->scanout+d->loop+d->retire+d->handoff+d->complete+tail;
                    assert(old+extra == wall+a->detail.excess-b->detail.excess);
                    const RNCompositeFlow *f = &s.flow;
                    assert(f->firstTime+f->laterTime==s.imports && f->scan+f->lock+f->lockedCopy+f->immediateTime+s.clientSync<=s.imports);
                    assert(f->deferredEncode<=d->loop);
                    if (split) {
                        const BOOL cut = alias || signal;
                        // The initial read/write of the two roots has no GPU seed yet.
                        const BOOL cold = !block && !k && !i;
                        const BOOL immediate = load || cold;
                        assert(s.batch.waits==1u+cut && f->first==1 && f->later==cut);
                        for (unsigned r=0; r<RN_CUT_COUNT; ++r)
                            assert(f->cuts[r]==(r==RN_CUT_EVENT ? signal : r==RN_CUT_ALIAS ? alias && !signal : 0));
                        assert(f->midHost==2u*cut && !f->midReadback);
                        assert(f->midHost+atomic_load(&caller->exports[RN_EXPORT_HOST])-finalBefore==3);
                        assert(f->immediate==immediate && f->blockedRW==immediate && !f->noDefer && !f->vram);
                        assert(f->dma.waits==immediate && !f->immediateFallback && !f->deferredFallback);
                        assert(f->immediateCopies==(cold ? 2u : load ? 1u+2u*alias : 0u));
                        assert(f->deferred==(alias && !load) && f->deferredCopies==2*f->deferred);
                        assert(f->immediateBytes==f->immediateCopies*row*h && f->deferredBytes==f->deferredCopies*row*h);
                        assert(a->splitCalls-b->splitCalls==cut && a->dmaCalls-b->dmaCalls==immediate &&
                               a->bothCalls-b->bothCalls==(cut && immediate));
                        assert(a->bothSlow-b->bothSlow==(cut && immediate && wall>=10000000));
                        assert(submits==s.batch.waits+f->dma.waits);
                    }
                } else assert(!s.start && !memcmp(&before,&after,sizeof(after)));
                if (split) {
                    assert(submits==1u+(alias||signal)+(load||(!block && !k && !i)));
                } else if (gpu) assert(submits == 1);
                for (unsigned j=0; j<3; j++) {
                    assert((IOSurfaceGetSeed(io[j]) != seeds[j]) == !!(mask & (1u<<j)));
                    if (!(mask & (1u<<j)) || i+2<warm+samples) continue;
                    assert(!IOSurfaceLock(io[j],kIOSurfaceLockReadOnly,NULL));
                    const uint8_t *base = IOSurfaceGetBaseAddress(io[j]);
                    for (unsigned y=0; y<heights[j]; y++) {
                        const uint32_t *line = (const uint32_t *)(base+y*pitch);
                        for (unsigned x=0; x<w; x++) {
                            const unsigned value = level-edge + (stages ? (x/(w/stripes))+j : 0);
                            const uint32_t expected = load && j==2 && x==w-1 ? oldPixel*0x01010101u :
                                0xff000000u | ((split ? colors[j] : value)*0x010101u);
                            if (line[x]!=expected) fprintf(stderr,"src=%u output=%u (%u,%u) %08x expected %08x\n",src,j,x,y,line[x],expected);
                            assert(line[x]==expected);
                        }
                        for (unsigned x=row; x<pitch; x++) assert(base[y*pitch+x]==0xa5);
                    }
                    assert(!IOSurfaceUnlock(io[j],kIOSurfaceLockReadOnly,NULL));
                    ++checks;
                }
                if (split) {
                    const RNCompositeFlow *f = &s.flow;
                    printf("split %u %u %u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                        block,mode,i,elapsed,wall,s.batch.waits,submits,s.imports,f->firstTime,f->laterTime,
                        f->immediateTime,f->dma.fence_ns,f->dma.waits,f->immediateBytes,f->deferredBytes,
                        f->deferredEncode,s.batch.fence_ns,f->midHost,f->cuts[RN_CUT_ALIAS]);
                } else if (timing && i>=warm && stages) {
                    printf("stages %u %u %u %u %u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu"
                           " %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                        block,mask,3*stripes,roots,i-warm,elapsed,wall,s.preBody,s.imports,s.clientSync,s.encode,
                        s.batch.submit_ns,s.batch.fence_ns,s.deferred,s.publish,d->setup,d->prewarm,d->begin,d->render,
                        d->vkPass,d->scanout,d->loop,d->retire,d->handoff,d->complete,tail,a->detail.excess-b->detail.excess,
                        d->hostBytes,d->readbackBytes,submits,t0);
                } else if (timing && i>=warm) printf("sample %u %u %u %u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                    block,src,n,i-warm,elapsed,wall,s.preBody,s.imports,s.encode,s.batch.submit_ns,s.batch.fence_ns,s.deferred,s.publish,s.batch.waits,submits,s.clientSync,t0);
            }
        }
        dispatch_sync(frameRetirement, ^{});
        // Keep the last sample intact when stdout and stderr share a log.
        fflush(stdout);
        rn_diag_report(YES);
        for (unsigned i=0; i<3; i++) CFRelease(io[i]);
        assert(checks == (split ? 48 : stages ? 54 : 36)*blocks);
        printf("composite: PASS (%u commands, %u full image and padding checks, report=%d, gpu=%d)\n",cases*blocks*(warm+samples),checks,report,gpu);
        return 0;
    }
}
