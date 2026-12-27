//! Preserve real desktop alpha in the DX12 composition surface. Windows uses
//! integer regions for hit testing, so smooth just the eight small corner
//! squares after the normal UI has been drawn. No desktop readback.
use super::{Outline, WindowFrame};
use eframe::{egui, egui_wgpu::{Callback, CallbackResources, CallbackTrait, ScreenDescriptor}};

impl WindowFrame {
    pub fn clear_behind_rail(&self, host: &egui::Ui) -> bool {
        if let Some(format) = self.format && !self.is_maximized() {
            let rect = host.max_rect();
            host.painter().add(Callback::new_paint_callback(rect, Mask { format, outline: None }));
            return true;
        }
        false
    }

    pub fn finish_edges(&self, ctx: &egui::Context) {
        if let (Some(format), Some(outline)) = (self.format, self.state.outline.get()) {
            ctx.debug_painter().add(Callback::new_paint_callback(
                ctx.content_rect(), Mask { format, outline: Some(outline) },
            ));
        }
    }
}

struct Mask {
    format: wgpu::TextureFormat,
    outline: Option<Outline>,
}

struct Pipeline(wgpu::RenderPipeline);

impl CallbackTrait for Mask {
    fn prepare(
        &self,
        device: &wgpu::Device,
        _: &wgpu::Queue,
        _: &ScreenDescriptor,
        _: &mut wgpu::CommandEncoder,
        resources: &mut CallbackResources,
    ) -> Vec<wgpu::CommandBuffer> {
        if resources.get::<Pipeline>().is_none() {
            let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor {
                label: Some("Window coverage"),
                source: wgpu::ShaderSource::Wgsl(include_str!("coverage.wgsl").into()),
            });
            let coverage = wgpu::BlendComponent {
                src_factor: wgpu::BlendFactor::Zero,
                dst_factor: wgpu::BlendFactor::SrcAlpha,
                operation: wgpu::BlendOperation::Add,
            };
            let pipeline = device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
                label: Some("Window coverage"),
                layout: None,
                vertex: wgpu::VertexState {
                    module: &shader, entry_point: Some("vertex"),
                    buffers: &[], compilation_options: Default::default(),
                },
                fragment: Some(wgpu::FragmentState {
                    module: &shader, entry_point: Some("fragment"),
                    compilation_options: Default::default(),
                    targets: &[Some(wgpu::ColorTargetState {
                        format: self.format,
                        blend: Some(wgpu::BlendState { color: coverage, alpha: coverage }),
                        write_mask: wgpu::ColorWrites::ALL,
                    })],
                }),
                primitive: Default::default(),
                depth_stencil: None, multisample: Default::default(),
                multiview: None, cache: None,
            });
            resources.insert(Pipeline(pipeline));
        }
        Vec::new()
    }

    fn paint(
        &self, info: egui::PaintCallbackInfo, pass: &mut wgpu::RenderPass<'static>,
        resources: &CallbackResources,
    ) {
        let Some(pipeline) = resources.get::<Pipeline>() else { return };
        pass.set_pipeline(&pipeline.0);
        let Some(o) = self.outline else {
            // The current viewport is exactly the rail's reserved area.
            pass.draw(0..3, 4..5);
            return;
        };
        let [width, height] = info.screen_size_px.map(|v| v as i32);
        if width != o.width || height != o.height { return; }
        for (left, right) in [(0, o.rail_end), (o.body_start, width)] {
            let radius = o.diameter.min(right - left).min(height) as f32 * 0.5;
            if radius < 1. { continue; }
            for i in 0..4 {
                let x = if i & 1 == 0 { left as f32 } else { right as f32 - radius };
                let y = if i & 2 == 0 { 0. } else { height as f32 - radius };
                pass.set_viewport(x, y, radius, radius, 0., 1.);
                pass.draw(0..3, i..i + 1);
            }
        }
    }
}
