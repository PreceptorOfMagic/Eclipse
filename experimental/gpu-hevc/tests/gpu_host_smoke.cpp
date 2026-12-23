// SPDX-License-Identifier: GPL-3.0-only
// One host DLL on one make of GPU, without the x265 header fixtures gpu_library_smoke needs: opens the DLL the way
// Umbra does (rate control on), encodes a moving pattern with an IDR in the middle, writes the stream for an
// independent decode and reports the time per picture.
#include "opencl_runtime.h"
#include "d3d11_interop.h"
#include "d3d11_pattern.h"
#include "aurora_gpu_hevc.h"
int main(int argc,char** argv) {
    try {
        std::cout<<std::unitbuf;
        if(argc!=10)throw std::runtime_error("Usage: gpu_host_smoke dll kernels NVIDIA|AMD|INTEL width height depth frames kbps output.hevc");
        const uint32_t width=std::stoul(argv[4]),height=std::stoul(argv[5]),depth=std::stoul(argv[6]),frames=std::stoul(argv[7]),kbps=std::stoul(argv[8]);
        OpenCL cl;D3D11Sharing sharing(cl,argv[3]);Pattern pattern(sharing.device.Get());
        auto path=std::filesystem::absolute(argv[1]);
        HMODULE module=LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!module)throw std::runtime_error("DLL load failed Windows="+std::to_string(GetLastError()));
        auto open=reinterpret_cast<decltype(&agh_open)>(GetProcAddress(module,"agh_open"));
        auto encode=reinterpret_cast<decltype(&agh_encode)>(GetProcAddress(module,"agh_encode"));
        auto close=reinterpret_cast<decltype(&agh_close)>(GetProcAddress(module,"agh_close"));
        if(!open || !encode || !close)throw std::runtime_error("DLL exports missing");
        const unsigned mode=depth==10?2:0;
        D3D11_TEXTURE2D_DESC desc={};desc.Width=width;desc.Height=height;desc.MipLevels=1;desc.ArraySize=1;desc.SampleDesc.Count=1;
        desc.Format=mode?DXGI_FORMAT_R16G16B16A16_FLOAT:DXGI_FORMAT_B8G8R8A8_UNORM;desc.Usage=D3D11_USAGE_DEFAULT;desc.BindFlags=D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> texture;ComPtr<ID3D11RenderTargetView> view;
        dxCheck(sharing.device->CreateTexture2D(&desc,nullptr,&texture),"texture");dxCheck(sharing.device->CreateRenderTargetView(texture.Get(),nullptr,&view),"view");
        agh_config config={sizeof(agh_config),AGH_ABI_VERSION,width,height,depth,mode==2?1u:0u,sharing.device.Get(),argv[2],kbps,60};
        char error[1024]={};
        agh_session* session=open(&config,error,sizeof(error));
        if(!session)throw std::runtime_error(std::string("open: ")+error);
        std::ofstream out(argv[9],std::ios::binary);double total=0,worst=0;size_t bytes=0;
        for(uint32_t frame=0;frame<frames;frame++) {
            const bool idr=frame==0 || frame==frames/2;pattern.draw(view.Get(),frame,mode,width,height);
            agh_packet packet={};packet.size=sizeof(packet);
            if(encode(session,texture.Get(),uint64_t(frame)+1,idr?1u:0u,&packet,error,sizeof(error)))throw std::runtime_error(std::string("encode: ")+error);
            if(!packet.bytes || packet.is_idr!=(idr?1u:0u))throw std::runtime_error("packet identity mismatch");
            if(!out.write(reinterpret_cast<const char*>(packet.data),std::streamsize(packet.bytes)))throw std::runtime_error("write failed");
            bytes+=packet.bytes;if(frame){total+=packet.submit_to_packet_ms;worst=(std::max)(worst,packet.submit_to_packet_ms);}
        }
        close(session);
        std::cout<<"RESULT PASS frames="<<frames<<" bytes="<<bytes<<" mean_ms="<<(frames>1?total/(frames-1):0)<<" worst_ms="<<worst<<'\n';return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}
}
