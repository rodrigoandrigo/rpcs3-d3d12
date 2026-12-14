#include "stdafx.h"
#include "D3D12NativeUI.h"
#include "D3D12HostDraw.h"
#include "D3D12Presentation.h"
#include "D3D12RuntimeStatus.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/Cell/timers.hpp"
#include <unordered_map>
#include <cmath>
#include "Utilities/File.h"
#include "Utilities/RuntimeMenuProbe.h"
#include <bit>
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
namespace d3d12::ui
{
	using namespace rsx::overlays;
	struct texture
	{
		unsigned w = 0, h = 0, layers = 1;
		bool font = false;
		std::vector<u8> data;
		std::unordered_map<unsigned, std::shared_ptr<texture>> blurred;
	};
	struct draw
	{
		compiled_resource::command command;
		std::shared_ptr<texture> image;
	};
	struct snapshot
	{
		unsigned width = 0, height = 0;
		std::vector<draw> draws;
	};
	struct session
	{
		std::mutex mutex;
		cpu_frame clean{};
        int last_visibility = -1;
		std::unordered_map<const void*, std::shared_ptr<texture>> images;
		resource_config resources;
		session()
		{
			resources.load_files();
		}
	};
	// Same 3x3 triangle-pattern blur as OverlayRenderFS.glsl. Cache static
	// poster filtering rather than evaluating 27 extra samples for every UI frame.
	static std::shared_ptr<texture> blur(std::shared_ptr<texture> source, unsigned strength)
	{
		if (!strength || source->font)
			return source;
		auto& cached = source->blurred[strength];
		if (cached)
			return cached;
		cached = std::make_shared<texture>();
		cached->w = source->w;
		cached->h = source->h;
		cached->data.resize(source->data.size());
		auto sample = [&](float x, float y, int channel)
		{
			int ix = int(std::floor(x)), iy = int(std::floor(y));
			float fx = x - ix, fy = y - iy, value = 0;
			for (int j = 0; j < 2; ++j)
				for (int i = 0; i < 2; ++i)
				{
					size_t index = (size_t(std::clamp(iy + j, 0, int(source->h) - 1)) * source->w + std::clamp(ix + i, 0, int(source->w) - 1)) * 4 + channel;
					if (index < source->data.size())
						value += source->data[index] * (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
				}
			return value;
		};
		const float dx = std::max(1.f, source->w / 640.f), dy = std::max(1.f, source->h / 360.f), amount = strength * .01f;
		for (unsigned y = 0; y < source->h; ++y)
			for (unsigned x = 0; x < source->w; ++x)
				for (int c = 0; c < 4; ++c)
				{
					float sum = 0;
					for (int k = 0; k < 3; ++k)
						for (int j = -1; j <= 1; ++j)
							for (int i = -1; i <= 1; ++i)
								sum += sample(x + (k == 0 ? -1.f : k == 1 ? 1.f :
																			0.f) +
												  i * dx,
										   y + (k == 2 ? 1.f : 0.f) + j * dy, c) *
								       (i == 0 ? 2.f : 1.f) * (j == 0 ? 2.f : 1.f);
					size_t index = (size_t(y) * source->w + x) * 4 + c;
					if (index < cached->data.size())
						cached->data[index] = static_cast<u8>(std::clamp(std::lround(source->data[index] * (1 - amount) + (sum / 48) * amount), 0l, 255l));
				}
		return cached;
	}
	std::shared_ptr<session> create()
	{
		return std::make_shared<session>();
	}
	std::shared_ptr<snapshot> capture(session& state, rsx::thread& owner, unsigned width, unsigned height)
	{
		auto result = std::make_shared<snapshot>();
		result->width = width;
		result->height = height;
		auto* manager = owner.overlay_manager();
		if (!manager)
			return result;
		std::vector<u32> retired;
		{
			std::lock_guard lock(*manager);
			for (const auto& view : manager->get_views())
			{
				view->set_render_viewport(static_cast<u16>(width), static_cast<u16>(height));
				if (view->status_flags & status_bits::invalidate_image_cache)
				{
					state.images.clear();
					view->status_flags.clear(status_bits::invalidate_image_cache);
				}
				auto compiled = view->get_compiled();
				const float sx = float(width) / view->get_virtual_width(), sy = float(height) / view->get_virtual_height();
				for (auto& command : compiled.draw_commands)
				{
					std::shared_ptr<texture> image;
					if (command.config.texture_ref == font_file && command.config.font_ref)
					{
						auto* font = command.config.font_ref;
						const auto dims = font->get_glyph_data_dimensions();
						auto& cache = state.images[font];
						if (!cache || cache->layers != dims.depth)
						{
							cache = std::make_shared<texture>();
							cache->w = dims.width;
							cache->h = dims.height;
							cache->layers = dims.depth;
							cache->font = true;
							cache->data = font->get_glyph_data();
						}
						image = cache;
					}
					else
					{
						const image_info_base* raw = nullptr;
						if (command.config.texture_ref == raw_image)
							raw = static_cast<const image_info_base*>(command.config.external_data_ref);
						else if (command.config.texture_ref > 0 && command.config.texture_ref < raw_image && command.config.texture_ref <= state.resources.texture_raw_data.size())
							raw = state.resources.texture_raw_data[command.config.texture_ref - 1].get();
						if (raw && raw->get_data() && raw->w > 0 && raw->h > 0)
						{
							auto& cache = state.images[raw];
							if (!cache || raw->dirty || cache->w != unsigned(raw->w) || cache->h != unsigned(raw->h))
							{
								cache = std::make_shared<texture>();
								cache->w = raw->w;
								cache->h = raw->h;
								cache->data.assign(raw->get_data(), raw->get_data() + raw->size_bytes());
								raw->dirty = false;
							}
							image = cache;
						}
					}
					if (image)
						image = blur(image, command.config.blur_strength);
					command.config.sdf_config.transform({0.f, 0.f, float(width), float(height)}, {float(view->get_virtual_width()), float(view->get_virtual_height())});
					if (command.config.clip_region)
					{
						command.config.clip_rect.x1 *= sx;
						command.config.clip_rect.x2 *= sx;
						command.config.clip_rect.y1 *= sy;
						command.config.clip_rect.y2 *= sy;
					}
					for (auto& v : command.verts)
					{
						v[0] *= sx;
						v[1] *= sy;
						if (!command.config.disable_vertex_snap)
						{
							v[0] = std::floor(v[0] + .5f);
							v[1] = std::floor(v[1] + .5f);
						}
					}
					if (command.config.pulse_glow)
						command.config.color.a *= .5f * (std::sin(command.config.get_sinus_value()) + 1.f);
					result->draws.push_back({std::move(command), std::move(image)});
				}
				view->update(get_system_time());
			}
			for (const auto& removed : manager->get_dirty())
				retired.push_back(removed->uid);
		}
		if (!retired.empty())
		{
			manager->dispose(retired);
			state.images.clear();
		}
		if(menu_probe::enabled())
		{
			u64 hash=14695981039346656037ull;unsigned vertices=0,guides=0;
			float x0=float(width),y0=float(height),x1=0,y1=0,alpha=0;
			std::string lines="[";bool first=true;
			for(const auto& d:result->draws)
			{
				vertices+=d.command.verts.size();alpha=std::max(alpha,d.command.config.color.a);
				if(d.command.config.primitives==primitive_type::line_strip){if(!first)lines+=",";first=false;lines+=std::to_string(d.command.verts.size());}
				if(d.command.config.primitives==primitive_type::line_list)guides+=d.command.verts.size();
				for(auto v:d.command.verts)
				{
					x0=std::min(x0,v[0]);y0=std::min(y0,v[1]);x1=std::max(x1,v[0]);y1=std::max(y1,v[1]);
					for(unsigned c=0;c<4;++c){hash^=std::bit_cast<u32>(v[c]);hash*=1099511628211ull;}
				}
			}
			menu_probe::emit("ui_draws",fmt::format("{\"commands\":%u,\"vertices\":%u,\"guide_vertices\":%u,\"lines\":%s],\"bbox\":[%f,%f,%f,%f],\"alpha\":%f,\"geometry_hash\":\"%llx\"}",u32(result->draws.size()),vertices,guides,lines,x0,y0,x1,y1,alpha,hash));
		}
		return result;
	}
	static float smooth(float a, float b, float x)
	{
		float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
		return t * t * (3 - 2 * t);
	}
	static float distance(const compiled_resource::sdf_config_t& s, float x, float y)
	{
		float px = std::floor(x) - s.cx, py = std::floor(y) - s.cy;
		if (s.func == sdf_function::ellipse || s.func == sdf_function::pie)
			return (std::hypot(px / std::max(s.hx, .001f), py / std::max(s.hy, .001f)) - 1) * std::hypot(s.hx, s.hy);
		float r = s.func == sdf_function::rounded_box ? s.br : 0.f;
		float qx = std::abs(px) - (s.hx - r), qy = std::abs(py) - (s.hy - r);
		return std::hypot(std::max(qx, 0.f), std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - r;
	}
	static void pixel(cpu_frame& frame, const draw& draw, int x, int y, float u, float v)
	{
		auto color = draw.command.config.color;
		const auto& config = draw.command.config;
		if (config.clip_region && (x + .5f < config.clip_rect.x1 || x + .5f > config.clip_rect.x2 || y + .5f < config.clip_rect.y1 || y + .5f > config.clip_rect.y2))
			return;
		if (config.sdf_config.func != sdf_function::none)
		{
			const auto& s = config.sdf_config;
			float d = distance(s, x + .5f, y + .5f);
			float fw = std::max(.001f, std::abs(distance(s, x + 1.5f, y + .5f) - d) + std::abs(distance(s, x + .5f, y + 1.5f) - d));
			float inner = smooth(-s.bw + fw, -s.bw - fw, d), outer = smooth(fw, -fw, d);
			auto border = s.border_color;
			color = {border.r * outer * (1 - inner) + color.r * inner, border.g * outer * (1 - inner) + color.g * inner,
				border.b * outer * (1 - inner) + color.b * inner, border.a * outer * (1 - inner) + color.a * inner};
			if (s.func == sdf_function::pie && s.ca < 360.f)
			{
				float theta = std::atan2(std::floor(x + .5f) - s.cx, -(std::floor(y + .5f) - s.cy)) * 180.f / 3.14159265f;
				if (theta < 0)
					theta += 360;
				if (theta > s.ca)
					color.a = 0;
			}
		}
		if (auto& image = draw.image)
		{
			int layer = image->font ? int(std::floor(v)) : 0;
			if (image->font)
				v -= std::floor(v);
			float tx = u * image->w - .5f, ty = v * image->h - .5f;
			int ix = int(std::floor(tx)), iy = int(std::floor(ty));
			float fx = tx - ix, fy = ty - iy;
			float sampled[4]{};
			for (int j = 0; j < 2; ++j)
				for (int i = 0; i < 2; ++i)
				{
					auto xx = std::clamp(ix + i, 0, int(image->w) - 1), yy = std::clamp(iy + j, 0, int(image->h) - 1);
					auto index = (size_t(std::clamp(layer, 0, int(image->layers) - 1)) * image->w * image->h + size_t(yy) * image->w + xx) * (image->font ? 1 : 4);
					float weight = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
					for (int c = 0; c < 4; ++c)
						if (index + (image->font ? 0 : c) < image->data.size())
							sampled[c] += image->data[index + (image->font ? 0 : c)] * (weight / 255.f);
				}
			color.r *= sampled[0];
			color.g *= sampled[1];
			color.b *= sampled[2];
			color.a *= sampled[3];
		}
		float alpha = std::clamp(color.a, 0.f, 1.f);
		if (alpha <= 0)
			return;
		auto* dst = frame.pixels.data() + (size_t(y) * frame.width + x) * 4;
		const float src[]{color.b, color.g, color.r};
		for (int c = 0; c < 3; ++c)
			dst[c] = static_cast<u8>(std::clamp(std::lround(src[c] * alpha * 255 + dst[c] * (1 - alpha)), 0l, 255l));
		dst[3] = 255;
	}
	static void render(cpu_frame& frame, const snapshot& ui)
	{
		for (const auto& d : ui.draws)
		{
			const auto& verts = d.command.verts;
			auto triangle = [&](vertex a, vertex b, vertex c)
			{
				auto edge = [](const vertex& a, const vertex& b, float x, float y)
				{
					return (b.values[0] - a.values[0]) * (y - a.values[1]) - (b.values[1] - a.values[1]) * (x - a.values[0]);
				};
				float area = edge(a, b, c[0], c[1]);
				if (std::abs(area) < .00001f)
					return;
				if (area < 0)
				{
					std::swap(b, c);
					area = -area;
				}
				int x0 = std::max(0, int(std::floor(std::min({a[0], b[0], c[0]})))), x1 = std::min(int(frame.width), int(std::ceil(std::max({a[0], b[0], c[0]}))));
				int y0 = std::max(0, int(std::floor(std::min({a[1], b[1], c[1]})))), y1 = std::min(int(frame.height), int(std::ceil(std::max({a[1], b[1], c[1]}))));
				auto top = [](vertex a, vertex b)
				{
					return b[1] < a[1] || (b[1] == a[1] && b[0] > a[0]);
				};
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						float wa = edge(b, c, x + .5f, y + .5f), wb = edge(c, a, x + .5f, y + .5f), wc = edge(a, b, x + .5f, y + .5f);
						if (wa < 0 || wb < 0 || wc < 0 || (wa == 0 && !top(b, c)) || (wb == 0 && !top(c, a)) || (wc == 0 && !top(a, b)))
							continue;
						pixel(frame, d, x, y, (wa * a[2] + wb * b[2] + wc * c[2]) / area, (wa * a[3] + wb * b[3] + wc * c[3]) / area);
					}
			};
			auto line = [&](vertex a, vertex b)
			{
				int steps = std::max(1, int(std::ceil(std::max(std::abs(b[0] - a[0]), std::abs(b[1] - a[1])))));
				for (int i = 0; i <= steps; ++i)
				{
					float t = float(i) / steps;
					int x = int(a[0] + (b[0] - a[0]) * t), y = int(a[1] + (b[1] - a[1]) * t);
					if (x >= 0 && y >= 0 && x < int(frame.width) && y < int(frame.height))
						pixel(frame, d, x, y, 0, 0);
				}
			};
			switch (d.command.config.primitives)
			{
			case primitive_type::quad_list:
				for (size_t i = 0; i + 3 < verts.size(); i += 4)
				{
					triangle(verts[i], verts[i + 1], verts[i + 2]);
					triangle(verts[i + 2], verts[i + 1], verts[i + 3]);
				}
				break;
			case primitive_type::triangle_strip:
				for (size_t i = 2; i < verts.size(); ++i)
					triangle(verts[i - 2], verts[i - 1], verts[i]);
				break;
			case primitive_type::triangle_fan:
				for (size_t i = 2; i < verts.size(); ++i)
					triangle(verts[0], verts[i - 1], verts[i]);
				break;
			case primitive_type::line_list:
				for (size_t i = 1; i < verts.size(); i += 2)
					line(verts[i - 1], verts[i]);
				break;
			case primitive_type::line_strip:
				for (size_t i = 1; i < verts.size(); ++i)
					line(verts[i - 1], verts[i]);
				break;
			}
		}
	}
	void checkpoint(session& state, rsx::thread& owner, const std::string& path)
	{
		cpu_frame frame{};
		frame.width = 1280;
		frame.height = 720;
		frame.pixels.resize(size_t(frame.width) * frame.height * 4);
		auto compiled = capture(state, owner, frame.width, frame.height);
		ensure(!compiled->draws.empty());
		render(frame, *compiled);
		for (size_t i = 0; i < frame.pixels.size(); i += 4)
			std::swap(frame.pixels[i], frame.pixels[i + 2]);
		std::vector<u8> png;
		ensure(stbi_write_png_to_func([](void* ctx, void* data, int size)
			{
				auto& out = *static_cast<std::vector<u8>*>(ctx);
				out.insert(out.end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
			},
			&png, frame.width, frame.height, 4, frame.pixels.data(), frame.width * 4));
		ensure(fs::write_file(path, fs::rewrite, png));
		rsx_log.success("D3D12_SHARED_UI_CAPTURE: %s commands=%u", path, compiled->draws.size());
	}
    void render_gpu(host::renderer& gpu,ID3D11DeviceContext* context,ID3D11RenderTargetView* target,std::shared_ptr<snapshot> ui)
    {
        if(!ui||ui->draws.empty())return;
        std::vector<host::vertex> vertices;
        struct batch {const draw* source;UINT first,count;D3D11_PRIMITIVE_TOPOLOGY topology;};
        std::vector<batch> batches;
        for(const auto& d:ui->draws)
        {
            const UINT first=UINT(vertices.size());const auto& v=d.command.verts;
            auto append=[&](size_t n){vertices.push_back({v[n].values[0],v[n].values[1],v[n].values[2],v[n].values[3]});};
            D3D11_PRIMITIVE_TOPOLOGY topology=D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            switch(d.command.config.primitives)
            {
            case primitive_type::quad_list:for(size_t i=0;i+3<v.size();i+=4){append(i);append(i+1);append(i+2);append(i+2);append(i+1);append(i+3);}break;
            case primitive_type::triangle_strip:for(size_t i=2;i<v.size();++i){append(i-2);append(i-1);append(i);}break;
            case primitive_type::triangle_fan:for(size_t i=2;i<v.size();++i){append(0);append(i-1);append(i);}break;
            case primitive_type::line_list:topology=D3D11_PRIMITIVE_TOPOLOGY_LINELIST;for(size_t i=0;i<v.size();++i)append(i);break;
            case primitive_type::line_strip:topology=D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;for(size_t i=0;i<v.size();++i)append(i);break;
            }
            batches.push_back({&d,first,UINT(vertices.size())-first,topology});
        }
        gpu.bind(context,target,ui->width,ui->height);gpu.begin_ui(context,vertices);
        for(const auto& b:batches)
        {
            if(!b.count)continue;const auto& d=*b.source;const auto& config=d.command.config;const auto& shape=config.sdf_config;
            host::draw_constants data{};data.screen[0]=float(ui->width);data.screen[1]=float(ui->height);data.screen[2]=d.image?(d.image->font?2.f:1.f):0;data.screen[3]=config.clip_region?1.f:0.f;
            const float color[]{config.color.r,config.color.g,config.color.b,config.color.a};std::copy_n(color,4,data.color);
            const float clip[]{config.clip_rect.x1,config.clip_rect.y1,config.clip_rect.x2,config.clip_rect.y2};std::copy_n(clip,4,data.clip);
            const float geometry[]{shape.cx,shape.cy,shape.hx,shape.hy};std::copy_n(geometry,4,data.shape);
            const float border[]{shape.border_color.r,shape.border_color.g,shape.border_color.b,shape.border_color.a};std::copy_n(border,4,data.border);
            data.params[0]=float(static_cast<u8>(shape.func));data.params[1]=shape.br;data.params[2]=shape.bw;data.params[3]=shape.ca;
            ID3D11ShaderResourceView* image=nullptr;
            if(d.image)image=gpu.texture(d.image,d.image->w,d.image->h,d.image->layers,d.image->font,d.image->data.data());
            gpu.draw(context,data,image,b.topology,b.count,b.first);
            ++d3d12::runtime::gpu_overlay_draws;
        }
    }
	void deliver(session& state, std::shared_ptr<snapshot> ui, cpu_frame&& frame, GSFrameBase& host)
	{
		{
			std::lock_guard lock(state.mutex);
			state.clean = frame;
		}
        const int visible=ui&&!ui->draws.empty();
        if(state.last_visibility!=visible)
        {rsx_log.notice("D3D12_SHARED_UI: visible=%u commands=%u",visible,ui?ui->draws.size():0);state.last_visibility=visible;}
		if (ui && !ui->draws.empty())
			render(frame, *ui);
		if (host.can_consume_frame())
			host.present_frame(std::move(frame.pixels), frame.width * 4, frame.width, frame.height, true);
	}
	void refresh(session& state, rsx::thread& owner, GSFrameBase& host)
	{
        if(presentation().gpu_consumer())
        {
            presentation().refresh_overlay(capture(state,owner,host.client_width(),host.client_height()));return;
        }
		cpu_frame frame;
		{
			std::lock_guard lock(state.mutex);
			frame = state.clean;
		}
		if (!frame.width || !frame.height)
		{
			frame.width = std::max(1, host.client_width());
			frame.height = std::max(1, host.client_height());
			frame.pixels.resize(size_t(frame.width) * frame.height * 4);
			for (size_t i = 3; i < frame.pixels.size(); i += 4)
				frame.pixels[i] = 255;
		}
		auto ui = capture(state, owner, frame.width, frame.height);
		render(frame, *ui);
		if (host.can_consume_frame())
			host.present_frame(std::move(frame.pixels), frame.width * 4, frame.width, frame.height, true);
	}
} // namespace d3d12::ui
