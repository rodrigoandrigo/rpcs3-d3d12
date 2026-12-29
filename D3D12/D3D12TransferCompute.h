#pragma once
#include "D3D12ResourceStates.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <memory>
#include <atomic>
#include <stdexcept>
#include <cstdint>
#include <cstring>
#include <span>
#include <bit>
namespace d3d12
{
	// Raw-buffer transforms preserve guest bitfields; normalized typed SRVs would lose precision.
	enum class transfer_codec : UINT
	{
		copy,
		swap16,
		swap32,
		stencil4,
		stencil8,
		unorm16,
		e4m12,
		raw24,
		float24,
		unorm24,
		guest_unorm16,
		guest_e4m12,
		guest_raw24,
		guest_float24,
		guest_unorm24,
		rgb655,
		rgb5a1,
		rb_rg,
		br_gr,
		zero
	};
	struct transfer_transform
	{
		UINT width = 0, height = 0, samples = 1;
		transfer_codec codec = transfer_codec::copy;
		UINT row_pitch = 0;
	};
	inline std::atomic<uint64_t> transfer_gpu_dispatches{}, transfer_gpu_bytes{}, transfer_cpu_upload_bytes{}, transfer_resident_input_bytes{};
	inline void transfer_check(HRESULT hr)
	{
		if (FAILED(hr))
			throw std::runtime_error("D3D12 GPU transfer HRESULT " + std::to_string(unsigned(hr)));
	}
	struct transfer_pipeline
	{
		Microsoft::WRL::ComPtr<ID3D12Device> device;
		Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
		void init(ID3D12Device* d)
		{
			if (device.Get() != d)
			{
				root.Reset();
				pso.Reset();
				device = d;
			}
			if (pso)
				return;
			D3D12_ROOT_PARAMETER p[3]{};
			p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			p[0].Descriptor.ShaderRegister = 0;
			p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			p[1].Descriptor.ShaderRegister = 0;
			p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			p[2].Constants = {0, 0, 20};
			D3D12_ROOT_SIGNATURE_DESC r{};
			r.NumParameters = 3;
			r.pParameters = p;
			Microsoft::WRL::ComPtr<ID3DBlob> blob, error, shader;
			transfer_check(D3D12SerializeRootSignature(&r, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
			transfer_check(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
			const char* code = R"hlsl(
ByteAddressBuffer src:register(t0);RWByteAddressBuffer dst:register(u0);
cbuffer Params:register(b0){uint iw,ih,ow,oh;uint stride,outStride,pitch,base;uint sx,sy,codec,total;uint opitch,idepth,slicePitch,border;uint sw,sh,layout,reserved;}
uint byteAt(uint i){return (src.Load(i&~3u)>>((i&3u)*8))&255;}
uint rounded(float f){uint whole=(uint)f;return whole+(f-float(whole)>=0.5?1:0);}
uint norm24(uint b){
 if((b&0x80000000)!=0 || (b&0x7fffffff)>0x7f800000)return 0;
 if(b>=0x3f800000)return 16777215;
 uint e=b>>23;if(e==0)return 0;uint m=(b&0x7fffff)|0x800000;
 // Exact 48-bit product m * (2^24 - 1), using only SM5 32-bit integer instructions.
 uint low=m<<24,high=m>>8;high-=low<m?1:0;low-=m;uint shift=150-e;
 if(shift>48)return 0;
 if(shift>32)return (high>>(shift-32))+((high>>(shift-33))&1);
 if(shift==32)return high+(low>>31);
 return ((low>>shift)|(high<<(32-shift)))+((low>>(shift-1))&1);
}
uint encode16(uint b){
 float f=asfloat(b);if(!(f>0))return 0;if(b>=0x3f7ff800)return 65535;
 if(b<0x38000000){uint e=b>>23;if(e==0)return 0;uint shift=123-e;if(shift>24)return 0;uint m=(b&0x7fffff)|0x800000;return (m>>shift)+((m>>(shift-1))&1);}
 return ((b-(111u<<23))+0x400u)>>11;
}
uint morton(uint x,uint y,uint z){uint at=0,bit=0,w=sw,h=sh,d=idepth;[loop]while(w>1||h>1||d>1){if(w>1){at|=(x&1)<<bit++;x>>=1;w>>=1;}if(h>1){at|=(y&1)<<bit++;y>>=1;h>>=1;}if(d>1){at|=(z&1)<<bit++;z>>=1;d>>=1;}}return at;}
uint sourceByte(uint x,uint y,uint z,uint c){
 x+=border;y+=border;uint at;
 if(layout==1){uint unit=min(stride,4u);at=morton(x*(stride/unit)+c/unit,y,z)*unit+c%unit;}
 else if(layout==2){uint group=z/4*4,n=min(4u,idepth-group);at=(group*iw*ih+(y*iw+x)*n+z%4)*stride+c;}
 else at=z*slicePitch+y*pitch+x*stride+c;
 return byteAt(base+at);
}
uint normalizedBits(uint v,uint bits){
 if(!v)return 0;uint k=firstbithigh(v),m=v<<(23-k);
 // Exact rounding of v/(2^N-1), without an approximate reciprocal or FP64.
 uint add=bits==24?1:(m+32767)/65535;
 return ((k+127-bits)<<23)+(m-0x800000)+add;
}
uint outputByte(uint i){
 uint row=i/opitch,within=i%opitch;if(within>=ow*outStride)return 0;
 uint c=within%outStride,x=within/outStride,y=row%oh,z=row/oh;
 if(reserved&&(x>=iw||y>=ih||z>=idepth))return 0;
 uint px=reserved?x:min(iw/sx-1,((2*(x/sx)+1)*(iw/sx))/(2*(ow/sx)))*sx+x%sx;
 uint py=reserved?y:min(ih/sy-1,((2*(y/sy)+1)*(ih/sy))/(2*(oh/sy)))*sy+y%sy;
 if(codec==17||codec==18){uint bx=x/2;uint a=sourceByte(bx,py,z,0),b=sourceByte(bx,py,z,1),g=sourceByte(bx,py,z,2),d=sourceByte(bx,py,z,3);return c==3?255:codec==17?(c==0?b:c==1?d:(x%2?g:a)):(c==0?a:c==1?g:(x%2?d:b));}
 if(codec==19)return 0;
 if(codec==1)c=c^1;if(codec==2)c=c^3;
 if(codec==3)return sourceByte(px,py,z,3);if(codec==4)return sourceByte(px,py,z,4);
 if(codec>=10){uint v=(sourceByte(px,py,z,0)<<8)|sourceByte(px,py,z,1),value=0;
  if(codec==10)value=normalizedBits(v,16);
  if(codec==11){uint e=v>>12,m=v&4095;value=e?((e+111)<<23)|(m<<11):asuint(float(m)*(1.0/134217728.0));}
  if(codec>=12&&codec<=14){v=(v<<8)|sourceByte(px,py,z,2);value=codec==12?v:codec==13?v<<7:normalizedBits(v,24);}
  if(codec==15)value=(v&0xf81f)|((v&0x3e0)<<1);
  if(codec==16){uint r=v>>11,g=(v>>6)&31,b=(v>>1)&31;value=((b*527+23)>>6)|(((g*527+23)>>6)<<8)|(((r*527+23)>>6)<<16)|((v&1)*255<<24);}
  return (value>>(c*8))&255;
 }
 if(codec>=5){uint b=sourceByte(px,py,z,0)|(sourceByte(px,py,z,1)<<8)|(sourceByte(px,py,z,2)<<16)|(sourceByte(px,py,z,3)<<24),v=0;
  if(codec==5){precise float value=saturate(asfloat(b))*65535.0;v=rounded(value);}
  if(codec==6)v=encode16(b);if(codec==7)v=b;if(codec==8)v=b>>7;if(codec==9)v=norm24(b);
  if(codec==5||codec==6)return (v>>((1-c)*8))&255;
  return c==3?0:(v>>((2-c)*8))&255;
 }
 return sourceByte(px,py,z,c);
}
[numthreads(64,1,1)]void main(uint3 g:SV_GroupID,uint3 t:SV_GroupThreadID){
 uint at=((g.y*65535+g.x)*64+t.x)*4;if(at>=total)return;
 uint word=0;[unroll]for(uint j=0;j<4;j++)if(at+j<total)word|=outputByte(at+j)<<(j*8);
 dst.Store(at,word);
})hlsl";
			const HRESULT hr = D3DCompile(code, strlen(code), "guest-transfer", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_IEEE_STRICTNESS, 0, &shader, &error);
			if (FAILED(hr))
				throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "GPU transfer compilation failed");
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
			desc.pRootSignature = root.Get();
			desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
			transfer_check(d->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
		}
	};
	inline std::shared_ptr<transfer_pipeline> transfer_pipeline_for(ID3D12Device* device)
	{
		static thread_local std::shared_ptr<transfer_pipeline> cached;
		if (!cached || cached->device.Get() != device)
			cached = std::make_shared<transfer_pipeline>();
		cached->init(device);
		return cached;
	}

	struct gpu_transfer
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> input, output;
		UINT constants[20]{};
		bool upload_input = false; // Input is already shader-readable: upload heap or resident producer.
		UINT64 input_offset = 0;
		UINT64 bytes = 0, aligned_bytes = 0;
		std::shared_ptr<transfer_pipeline> pipeline;
	};
	inline std::shared_ptr<gpu_transfer> prepare_gpu_transfer(ID3D12Device* device, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& f, UINT rows, UINT64 rowBytes, UINT64 size, transfer_transform transform, const gpu_transfer* recycled=nullptr)
	{
		UINT64 padded_end = 0;
		if (!format_contract::checked_footprint(f, rows, rowBytes, size, padded_end) || !f.Footprint.Width || rows != f.Footprint.Height || f.Footprint.Depth != 1 || rowBytes % f.Footprint.Width || f.Offset > UINT32_MAX || size > UINT32_MAX - 4)
			throw std::invalid_argument("Unsupported GPU transfer footprint");
		const UINT stride = UINT(rowBytes / f.Footprint.Width);
		if (!stride || stride > 16)
			throw std::invalid_argument("Unsupported GPU transfer texel size");
		const UINT sx = transform.samples > 1 ? 2 : 1, sy = transform.samples > 1 ? transform.samples / 2 : 1;
		const UINT w = transform.width ? transform.width : f.Footprint.Width, h = transform.height ? transform.height : rows;
		UINT outStride = stride;
		switch (transform.codec)
		{
		case transfer_codec::stencil4:
		case transfer_codec::stencil8: outStride = 1; break;
		case transfer_codec::unorm16:
		case transfer_codec::e4m12: outStride = 2; break;
		case transfer_codec::raw24:
		case transfer_codec::float24:
		case transfer_codec::unorm24: outStride = 4; break;
		default: break;
		}
		// Stencil plane footprints are driver-defined: compact R8 or packed 4/8-byte words.
		if (transform.codec == transfer_codec::stencil4 || transform.codec == transfer_codec::stencil8)
		{
			if (stride == 1)
				transform.codec = transfer_codec::copy;
			else if (stride == 4)
				transform.codec = transfer_codec::stencil4;
			else if (stride == 8)
				transform.codec = transfer_codec::stencil8;
		}
		const UINT codec = UINT(transform.codec);
		const UINT outputPitch = transform.row_pitch ? transform.row_pitch : w * outStride;
		if (codec > UINT(transfer_codec::unorm24) || !w || !h || w / sx > 16384 || h / sy > 16384 || f.Footprint.Width / sx > 16384 || rows / sy > 16384 || w % sx || h % sy || f.Footprint.Width % sx || rows % sy || (transform.samples != 1 && transform.samples != 2 && transform.samples != 4) ||
			(codec >= 5 && stride != 4 && !(codec == 8 && stride == 8)) || (codec == 3 && stride != 4) || (codec == 4 && stride != 8) || (codec == 1 && stride % 2) || (codec == 2 && stride % 4) ||
			UINT64(w) * outStride > outputPitch || UINT64(outputPitch) * h > UINT32_MAX - 4)
			throw std::invalid_argument("Invalid GPU transfer geometry/codec: codec=" + std::to_string(codec) + " stride=" + std::to_string(stride) + " samples=" + std::to_string(transform.samples));
		auto work = std::make_shared<gpu_transfer>();
		work->bytes = UINT64(outputPitch) * h;
		work->aligned_bytes = (work->bytes + 3) & ~uint64_t(3);
		work->pipeline = transfer_pipeline_for(device);
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Width = (size + 3) & ~uint64_t(3);
		// A recycled pair is supplied only after its readback fence and all
        // CPU consumers retire. The caller restores its recorded states.
        if(recycled && !recycled->upload_input && recycled->pipeline && recycled->pipeline->device.Get()==device &&
            recycled->input && recycled->input->GetDesc().Width>=desc.Width)
            work->input=recycled->input;
        else
		transfer_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&work->input)));
		desc.Width = work->aligned_bytes;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if(recycled && !recycled->upload_input && recycled->pipeline && recycled->pipeline->device.Get()==device &&
            recycled->output && recycled->output->GetDesc().Width>=desc.Width)
            work->output=recycled->output;
        else
		transfer_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&work->output)));
		const UINT c[]{f.Footprint.Width, rows, w, h, stride, outStride, f.Footprint.RowPitch, UINT(f.Offset), sx, sy, codec, UINT(work->bytes)};
		memcpy(work->constants, c, sizeof(c));
		work->constants[12] = outputPitch;
		work->constants[13] = 1;
		work->constants[14] = f.Footprint.RowPitch * rows;
		return work;
	}
	// Source snapshots remain raw guest bytes. All codec, swizzle, scaling and padding work runs on compute.
	struct guest_surface_source
	{
		std::span<const std::byte> bytes;
		UINT width = 0, height = 0, stride = 0, samples = 1;
		transfer_codec codec = transfer_codec::copy;
		bool has_stencil = false;
		UINT depth = 1, pitch = 0, slice_pitch = 0, border = 0, swizzle_width = 0, swizzle_height = 0, layout = 0;
		bool rescale = true;
		UINT output_depth = 0;
	};
	inline std::shared_ptr<gpu_transfer> prepare_gpu_upload(ID3D12Device* device, const guest_surface_source& source,
		transfer_codec codec, UINT width, UINT height, UINT outStride, UINT outPitch, ID3D12Resource* raw_upload = nullptr, UINT64 upload_offset = 0, ID3D12Resource* scratch = nullptr, bool initialize_input = true, ID3D12Resource* resident_input = nullptr, UINT64 resident_bytes = 0)
	{
		const auto inputBytes = resident_input ? resident_bytes : source.bytes.size();
		const UINT pitch = source.pitch ? source.pitch : source.width * source.stride;
		const UINT slice = source.slice_pitch ? source.slice_pitch : pitch * source.height;
		const UINT outputDepth = source.output_depth ? source.output_depth : source.depth;
		const UINT64 bytes = UINT64(outPitch) * height * outputDepth;
		if (!inputBytes || inputBytes > UINT32_MAX - 4 || !source.width || !source.height || !source.depth || source.depth > 2048 || outputDepth > 2048 || !source.stride || source.stride > 16 ||
			!width || !height || width > 32768 || height > 32768 || source.width > 32768 || source.height > 32768 ||
			(source.samples != 1 && source.samples != 2 && source.samples != 4) || outStride > 16 || !outStride || UINT64(width) * outStride > outPitch ||
			!bytes || bytes > UINT32_MAX - 4 || UINT(codec) > UINT(transfer_codec::zero) || source.layout > 2)
			throw std::invalid_argument("Invalid GPU guest upload geometry");
		const UINT mode = UINT(codec);
		UINT expected = source.stride;
		if (mode == 3 || mode == 4)
			expected = 1;
		else if (mode == 5 || mode == 6 || mode == 15)
			expected = 2;
		else if ((mode >= 7 && mode <= 14) || mode == 16 || mode == 17 || mode == 18)
			expected = 4;
		if ((mode != 19 && outStride != expected) || (mode == 1 && source.stride % 2) || (mode == 2 && source.stride % 4) ||
			(mode == 3 && source.stride < 4) || (mode == 4 && source.stride < 8) || ((mode == 10 || mode == 11 || mode == 15 || mode == 16) && source.stride != 2) ||
			((mode >= 12 && mode <= 14 || mode == 17 || mode == 18) && source.stride != 4))
			throw std::invalid_argument("Invalid GPU guest upload codec size");
		const UINT sx = source.samples > 1 ? 2 : 1, sy = source.samples > 1 ? source.samples / 2 : 1;
		if (width % sx || height % sy || source.width % sx || source.height % sy)
			throw std::invalid_argument("Invalid GPU guest upload sample grid");
		if (source.rescale && outputDepth != source.depth)
			throw std::invalid_argument("GPU volume scaling requires an explicit layout");
		const bool pair = codec == transfer_codec::rb_rg || codec == transfer_codec::br_gr;
		const UINT readWidth = pair ? (source.width + 1) / 2 : source.width;
		UINT64 required;
		if (source.layout == 1)
		{
			if (!std::has_single_bit(source.swizzle_width) || !std::has_single_bit(source.swizzle_height) || !std::has_single_bit(source.depth))
				throw std::invalid_argument("Invalid GPU Morton geometry");
			if (UINT64(source.width + source.border) * ((std::max)(source.stride, 4u) / 4) > source.swizzle_width || UINT64(source.height) + source.border > source.swizzle_height)
				throw std::invalid_argument("GPU Morton extent outside storage");
			required = UINT64(source.swizzle_width) * source.swizzle_height * source.depth * (std::min)(source.stride, 4u);
		}
		else if (source.layout == 2)
			required = UINT64(source.width) * source.height * source.depth * source.stride;
		else
			required = UINT64(source.depth - 1) * slice + UINT64(source.height + source.border - 1) * pitch + UINT64(readWidth + source.border) * source.stride;
		if (required > inputBytes)
			throw std::invalid_argument("GPU guest upload source outside snapshot");
		auto work = std::make_shared<gpu_transfer>();
		work->upload_input = true;
		work->bytes = bytes;
		work->aligned_bytes = (bytes + 3) & ~UINT64(3);
		work->pipeline = transfer_pipeline_for(device);
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = (inputBytes + 3) & ~UINT64(3);
		desc.Height = 1;
		desc.DepthOrArraySize = desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (resident_input)
        {
            D3D12_HEAP_PROPERTIES props{};
            transfer_check(resident_input->GetHeapProperties(&props,nullptr));
            const auto input_desc=resident_input->GetDesc();
            Microsoft::WRL::ComPtr<ID3D12Device> owner;
            transfer_check(resident_input->GetDevice(IID_PPV_ARGS(&owner)));
            if(raw_upload || upload_offset || scratch==resident_input || owner.Get()!=device || props.Type!=D3D12_HEAP_TYPE_DEFAULT ||
                input_desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER || input_desc.Width<desc.Width ||
                (input_desc.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
                throw std::invalid_argument("Invalid resident GPU transfer input");
            // Producer must record NON_PIXEL_SHADER_RESOURCE before this consumer.
            work->input=resident_input;
            transfer_resident_input_bytes+=inputBytes;
        }
        else
		if (raw_upload)
		{
			D3D12_HEAP_PROPERTIES props{};
			transfer_check(raw_upload->GetHeapProperties(&props, nullptr));
			if (props.Type != D3D12_HEAP_TYPE_UPLOAD || upload_offset % 4 || upload_offset > raw_upload->GetDesc().Width || desc.Width > raw_upload->GetDesc().Width - upload_offset)
				throw std::invalid_argument("Invalid guest upload ring allocation");
			work->input = raw_upload;
			work->input_offset = upload_offset;
		}
		else
			transfer_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&work->input)));
		if (!resident_input && initialize_input)
		{
			void* mapped = nullptr;
			const D3D12_RANGE noRead{};
			transfer_check(work->input->Map(0, &noRead, &mapped));
			auto* data = static_cast<std::byte*>(mapped) + work->input_offset;
			memcpy(data, source.bytes.data(), inputBytes);
			// Only the final raw-load padding needs initialization; copying covers the payload.
			memset(data + inputBytes, 0, size_t(desc.Width) - inputBytes);
			const D3D12_RANGE written{SIZE_T(work->input_offset), SIZE_T(work->input_offset + desc.Width)};
			work->input->Unmap(0, &written);
			transfer_cpu_upload_bytes += inputBytes;
		}
		else if (!raw_upload && !resident_input)
			throw std::invalid_argument("Shared GPU input requires an initialized upload");

		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		desc.Width = work->aligned_bytes;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if (scratch && scratch->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && scratch->GetDesc().Width >= desc.Width &&
			(scratch->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
			work->output = scratch;
		else
			transfer_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&work->output)));
		const UINT c[]{source.width, source.height, width, height, source.stride, outStride, pitch, 0, sx, sy, UINT(codec), UINT(bytes), outPitch, source.depth, slice, source.border, source.swizzle_width, source.swizzle_height, source.layout, source.rescale ? 0u : 1u};
		memcpy(work->constants, c, sizeof(c));
		return work;
	}

	inline void record_gpu_transfer(ID3D12GraphicsCommandList* cmd, const gpu_transfer& work)
	{
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition = {work.input.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
		if (!work.upload_input)
			barriers::record(cmd, 1, &b);
		cmd->SetComputeRootSignature(work.pipeline->root.Get());
		cmd->SetPipelineState(work.pipeline->pso.Get());
		cmd->SetComputeRootShaderResourceView(0, work.input->GetGPUVirtualAddress() + work.input_offset);
		cmd->SetComputeRootUnorderedAccessView(1, work.output->GetGPUVirtualAddress());
		cmd->SetComputeRoot32BitConstants(2, 20, work.constants, 0);
		const UINT groups = UINT((work.aligned_bytes / 4 + 63) / 64);
		cmd->Dispatch((std::min)(groups, 65535u), (groups + 65534) / 65535, 1);
		b.Transition = {work.output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		barriers::record(cmd, 1, &b);
		++transfer_gpu_dispatches;
		transfer_gpu_bytes += work.bytes;
	}
} // namespace d3d12
