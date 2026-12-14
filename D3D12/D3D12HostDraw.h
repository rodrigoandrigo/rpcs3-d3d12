#pragma once
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <vector>
#include <array>
#include <memory>
#include <unordered_map>
#include <stdexcept>
#include <string>
#include <cstring>
#include <algorithm>

namespace d3d12::host
{
inline void check(HRESULT hr){if(FAILED(hr))throw std::runtime_error("D3D12 GPU host HRESULT="+std::to_string(static_cast<unsigned>(hr)));}
struct vertex {float x,y,u,v;};
struct alignas(16) draw_constants
{
    float screen[4]{},color[4]{1,1,1,1},clip[4]{},shape[4]{},border[4]{},params[4]{};
};
inline constexpr char shader[]=R"(
cbuffer C:register(b0){float4 screen,color,clip_rect,shape,border,params;}
Texture2DArray<float4> image:register(t0);SamplerState linear_clamp:register(s0);
struct V{float4 p:SV_Position;float2 uv:TEXCOORD0;};
V vs(float2 p:POSITION,float2 uv:TEXCOORD0){V o;o.p=float4(p.x/screen.x*2-1,1-p.y/screen.y*2,0,1);o.uv=uv;return o;}
V full(uint id:SV_VertexID){V o;float2 uv=float2((id<<1)&2,id&2);o.p=float4(uv.x*2-1,1-uv.y*2,0,1);o.uv=uv;return o;}
float4 copy(V i):SV_Target{return image.Sample(linear_clamp,float3(i.uv,0));}
float distance_shape(float2 p){p=floor(p)-shape.xy;uint f=(uint)params.x;
 if(f==1||f==4)return (length(p/max(shape.zw,.001))-1)*length(shape.zw);
 float r=f==3?params.y:0;float2 q=abs(p)-(shape.zw-r);return length(max(q,0))+min(max(q.x,q.y),0)-r;}
float smooth_range(float a,float b,float x){float t=saturate((x-a)/(b-a));return t*t*(3-2*t);}
float4 ui(V i):SV_Target{
 if(screen.w>0&&(i.p.x<clip_rect.x||i.p.y<clip_rect.y||i.p.x>clip_rect.z||i.p.y>clip_rect.w))discard;
 float4 c=color;
 if(params.x>0){float d=distance_shape(i.p.xy);float fw=max(.001,abs(distance_shape(i.p.xy+float2(1,0))-d)+abs(distance_shape(i.p.xy+float2(0,1))-d));
 float inner=smooth_range(-params.z+fw,-params.z-fw,d),outer=smooth_range(fw,-fw,d);c=border*outer*(1-inner)+c*inner;
 if((uint)params.x==4&&params.w<360){float2 p=floor(i.p.xy)-shape.xy;float angle=atan2(p.x,-p.y)*57.2957795;if(angle<0)angle+=360;if(angle>params.w)c.a=0;}}
 if(screen.z>0){float layer=screen.z==2?floor(i.uv.y):0;float v=screen.z==2?frac(i.uv.y):i.uv.y;float4 t=image.Sample(linear_clamp,float3(i.uv.x,v,layer));c*=screen.z==2?t.rrrr:t;}
 return saturate(c);
})";
class renderer
{
    template<class T>using ptr=Microsoft::WRL::ComPtr<T>;
    ptr<ID3D11Device> device;ptr<ID3D11VertexShader> vs,full;ptr<ID3D11PixelShader> ps,copy;
    ptr<ID3D11InputLayout> layout;ptr<ID3D11Buffer> constants,vertices;
    ptr<ID3D11SamplerState> sampler;ptr<ID3D11BlendState> blend,opaque;
    ptr<ID3D11RasterizerState> raster;ptr<ID3D11DepthStencilState> depth;
    struct cached_texture {std::shared_ptr<const void> owner;ptr<ID3D11ShaderResourceView> view;size_t bytes;};
    std::unordered_map<const void*,cached_texture> textures;size_t texture_bytes=0,vertex_capacity=0;
    ptr<ID3DBlob> compile(const char* entry,const char* profile)
    {
        ptr<ID3DBlob> result,errors;HRESULT hr=D3DCompile(shader,sizeof(shader),"GPUHost",nullptr,nullptr,entry,profile,D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&result,&errors);
        if(FAILED(hr))throw std::runtime_error(errors?static_cast<const char*>(errors->GetBufferPointer()):"GPU host shader failed");return result;
    }
public:
    void init(ID3D11Device* d)
    {
        if(device.Get()==d)return;device=d;textures.clear();texture_bytes=0;vertices.Reset();vertex_capacity=0;
        auto v=compile("vs","vs_5_0"),f=compile("full","vs_5_0"),p=compile("ui","ps_5_0"),c=compile("copy","ps_5_0");
        check(d->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&vs));check(d->CreateVertexShader(f->GetBufferPointer(),f->GetBufferSize(),nullptr,&full));
        check(d->CreatePixelShader(p->GetBufferPointer(),p->GetBufferSize(),nullptr,&ps));check(d->CreatePixelShader(c->GetBufferPointer(),c->GetBufferSize(),nullptr,&copy));
        const D3D11_INPUT_ELEMENT_DESC elements[]={{"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},{"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0}};
        check(d->CreateInputLayout(elements,2,v->GetBufferPointer(),v->GetBufferSize(),&layout));
        D3D11_BUFFER_DESC cb{};cb.ByteWidth=sizeof(draw_constants);cb.Usage=D3D11_USAGE_DEFAULT;cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;check(d->CreateBuffer(&cb,nullptr,&constants));
        D3D11_SAMPLER_DESC sd{};sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;sd.MaxLOD=D3D11_FLOAT32_MAX;sd.ComparisonFunc=D3D11_COMPARISON_ALWAYS;check(d->CreateSamplerState(&sd,&sampler));
        D3D11_BLEND_DESC bd{};auto& b=bd.RenderTarget[0];b.RenderTargetWriteMask=15;b.SrcBlend=D3D11_BLEND_SRC_ALPHA;b.DestBlend=D3D11_BLEND_INV_SRC_ALPHA;b.BlendOp=D3D11_BLEND_OP_ADD;b.SrcBlendAlpha=D3D11_BLEND_ZERO;b.DestBlendAlpha=D3D11_BLEND_ONE;b.BlendOpAlpha=D3D11_BLEND_OP_ADD;check(d->CreateBlendState(&bd,&opaque));b.BlendEnable=TRUE;check(d->CreateBlendState(&bd,&blend));
        D3D11_RASTERIZER_DESC rd{};rd.FillMode=D3D11_FILL_SOLID;rd.CullMode=D3D11_CULL_NONE;rd.DepthClipEnable=TRUE;check(d->CreateRasterizerState(&rd,&raster));
        D3D11_DEPTH_STENCIL_DESC dd{};dd.DepthFunc=D3D11_COMPARISON_ALWAYS;dd.FrontFace.StencilFunc=dd.BackFace.StencilFunc=D3D11_COMPARISON_ALWAYS;dd.FrontFace.StencilFailOp=dd.FrontFace.StencilDepthFailOp=dd.FrontFace.StencilPassOp=D3D11_STENCIL_OP_KEEP;dd.BackFace=dd.FrontFace;check(d->CreateDepthStencilState(&dd,&depth));
    }
    void bind(ID3D11DeviceContext* c,ID3D11RenderTargetView* target,UINT w,UINT h)
    {
        c->OMSetRenderTargets(1,&target,nullptr);c->OMSetDepthStencilState(depth.Get(),0);c->RSSetState(raster.Get());
        D3D11_VIEWPORT viewport{0,0,float(w),float(h),0,1};c->RSSetViewports(1,&viewport);c->GSSetShader(nullptr,nullptr,0);c->HSSetShader(nullptr,nullptr,0);c->DSSetShader(nullptr,nullptr,0);
        auto* cb=constants.Get();auto* ss=sampler.Get();c->VSSetConstantBuffers(0,1,&cb);c->PSSetConstantBuffers(0,1,&cb);c->PSSetSamplers(0,1,&ss);
    }
    void blit(ID3D11DeviceContext* c,ID3D11RenderTargetView* target,ID3D11ShaderResourceView* image,UINT w,UINT h)
    {
        bind(c,target,w,h);c->OMSetBlendState(opaque.Get(),nullptr,~0u);c->IASetInputLayout(nullptr);c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(full.Get(),nullptr,0);c->PSSetShader(copy.Get(),nullptr,0);c->PSSetShaderResources(0,1,&image);c->Draw(3,0);ID3D11ShaderResourceView* null=nullptr;c->PSSetShaderResources(0,1,&null);
    }
    ID3D11ShaderResourceView* texture(std::shared_ptr<const void> owner,UINT w,UINT h,UINT layers,bool font,const void* bytes)
    {
        auto key=owner.get();if(auto i=textures.find(key);i!=textures.end())return i->second.view.Get();
        const size_t size=size_t(w)*h*layers*(font?1:4);if(texture_bytes+size>64*1024*1024){textures.clear();texture_bytes=0;}
        D3D11_TEXTURE2D_DESC td{};td.Width=w;td.Height=h;td.MipLevels=1;td.ArraySize=layers;td.Format=font?DXGI_FORMAT_R8_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_IMMUTABLE;td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        std::vector<D3D11_SUBRESOURCE_DATA> data(layers);for(UINT n=0;n<layers;++n)data[n]={static_cast<const unsigned char*>(bytes)+size_t(n)*w*h*(font?1:4),w*(font?1u:4u),0};
        ptr<ID3D11Texture2D> image;check(device->CreateTexture2D(&td,data.data(),&image));D3D11_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=td.Format;sd.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2DARRAY;sd.Texture2DArray.MipLevels=1;sd.Texture2DArray.ArraySize=layers;
        ptr<ID3D11ShaderResourceView> view;check(device->CreateShaderResourceView(image.Get(),&sd,&view));auto* result=view.Get();textures.emplace(key,cached_texture{std::move(owner),std::move(view),size});texture_bytes+=size;return result;
    }
    void begin_ui(ID3D11DeviceContext* c,const std::vector<vertex>& data)
    {
        if(data.empty())return;
        if(vertex_capacity<data.size()){vertex_capacity=data.size()*2;D3D11_BUFFER_DESC bd{};bd.ByteWidth=UINT(vertex_capacity*sizeof(vertex));bd.Usage=D3D11_USAGE_DYNAMIC;bd.BindFlags=D3D11_BIND_VERTEX_BUFFER;bd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;vertices.Reset();check(device->CreateBuffer(&bd,nullptr,&vertices));}
        D3D11_MAPPED_SUBRESOURCE mapped{};check(c->Map(vertices.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mapped));std::memcpy(mapped.pData,data.data(),data.size()*sizeof(vertex));c->Unmap(vertices.Get(),0);
        UINT stride=sizeof(vertex),offset=0;auto* vb=vertices.Get();c->IASetVertexBuffers(0,1,&vb,&stride,&offset);c->IASetInputLayout(layout.Get());c->VSSetShader(vs.Get(),nullptr,0);c->PSSetShader(ps.Get(),nullptr,0);c->OMSetBlendState(blend.Get(),nullptr,~0u);
    }
    void draw(ID3D11DeviceContext* c,const draw_constants& data,ID3D11ShaderResourceView* image,D3D11_PRIMITIVE_TOPOLOGY topology,UINT count,UINT first)
    {
        c->UpdateSubresource(constants.Get(),0,nullptr,&data,0,0);c->PSSetShaderResources(0,1,&image);c->IASetPrimitiveTopology(topology);c->Draw(count,first);
    }
};
}
