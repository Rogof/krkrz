#define NOMINMAX
#include "tjsCommHead.h"
#include "DrawDevice.h"
#include "SDLOGLDrawDevice.h"
#include "LayerIntf.h"
#include "LayerManager.h"
#include "MsgImpl.h"
#include "SysInitIntf.h"
#include "WindowIntf.h"
#include "LogIntf.h"
#include "ThreadIntf.h"
#include "ComplexRect.h"
#include "OGLSurfaceRect.h"
#include "EventIntf.h"
#include "WindowImpl.h"
#include "WindowForm.h"

#include "BitmapInfomation.h"
#include "TextureIntf.h"
#include "Application.h"
#include "OpenGLContext.h"
#include "MemoryOverlayGL.h"
#include "PadOverlayGL.h"
#include "PostRenderCallback.h"
#ifdef KRKRZ_USE_REPL
#include "ScreenCapture.h"
#endif

#include <algorithm>

#ifdef KRKRZ_HAS_ELEMENTS
#include "elements/ElementsDialogManager.h"
#include "OGLDialogRenderer.h"
#include <memory>
#endif

//---------------------------------------------------------------------------
tTVPSDLOGLDrawDevice::tTVPSDLOGLDrawDevice(iTJSDispatch2 *self)
 : Owner(nullptr)
 , Self(self)
 , NIWindow(nullptr)
 , GLContext(nullptr)
 , TextureClass(nullptr)
 , SurfaceWidth(0)
 , SurfaceHeight(0)
 , VideoPresenter(nullptr)
{
	if (Self) Self->AddRef();

	// overlay 動画 presenter factory を登録 (VideoOverlay が pull 経路で使う)。冪等。
	TVPRegisterGLVideoOverlayPresenterFactory();

	// 動画の配置矩形は presenter (GLVideoPresenter.cpp) が毎フレーム算出する。

	// 内部 Texture native class (TJS 公開はしない、internal use)
	TextureClass = TVPCreateNativeClass_Texture();
}

//---------------------------------------------------------------------------
tTVPSDLOGLDrawDevice::~tTVPSDLOGLDrawDevice()
{
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::Show()
{
	if (!GLContext) return;

	GLContext->MakeCurrent();
	InitPosition();

	if (ShowVideo()) {
		// 動画描画した場合はそれだけ
	} else if (LayerSlots.size() > 1 || (!LayerSlots.empty() && LayerSlots.front().TextureInstance)) {
		// ビューポート余白の背景色でクリア。
		tjs_uint32 bg = GetViewportBgColor();
		glClearColor(((bg >> 16) & 0xff) / 255.0f, ((bg >> 8) & 0xff) / 255.0f,
		             (bg & 0xff) / 255.0f, ((bg >> 24) & 0xff) / 255.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

		// 壁紙があれば余白として描画 (ゲーム描画より前)。
		TVPDrawGLViewportWallpaper(TextureDrawer, mWallpaperCache, *this,
			SurfaceWidth, SurfaceHeight);

		const bool blend = LayerSlots.size() > 1;
		if (blend) DrawExtraLayers(true);

		auto &main = LayerSlots.front();
		if (auto *texture = main.TextureInstance) {
			TextureDrawer.DrawTexture(texture->GetTexture(),
				SurfaceWidth, SurfaceHeight, main.Position,
				texture->GetWidth(), texture->GetHeight(), blend, blend);
		}

		if (blend) {
			DrawExtraLayers(false);
			glDisable(GL_BLEND);
		}
		// 再生矩形が指定された動画はゲーム画面の上へ重ねる (画面を覆う動画は ShowVideo 側)
		RenderPartialVideo();
	}

	// Layer 合成完了直後 + memoverlay の前に Elements ダイアログを上に貼る
	PresentDialogOverlay();

	// memoverlay の OpenGL 直接版描画 + 計測値更新 + log 出力。
	// SDL_Renderer 不在経路用に font 8x8 embed + shader/VBO で実装した独自描画。
	// SDLDrawDevice (SDL_Renderer 経路) は引き続き TVPRenderMemoryOverlay(renderer)。
	TVPRenderMemoryOverlayGL();
	TVPRenderPadOverlayGL();
	// プラグイン登録の post-render コールバック (仮想パッド等の GL ES 直描画)
	TVPDispatchPostRenderCallbacksGL();

#ifdef KRKRZ_USE_REPL
	// エージェント駆動: 保留中の画面キャプチャを Swap 直前に読み戻して保存。
	if (TVPHasPendingScreenCapture()) {
		tTVPScreenCaptureReq req;
		if (TVPTakeScreenCaptureRequest(req)) {
			int fw = SurfaceWidth, fh = SurfaceHeight;
			if (fw > 0 && fh > 0) {
				std::vector<unsigned char> buf((size_t)fw * fh * 4);
				glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
				TVPSaveGLReadback(req, buf.data(), fw, fh);
			} else {
				TVPSetScreenCaptureResult(req.path, 0, 0, false);
			}
		}
	}
#endif // KRKRZ_USE_REPL

	GLContext->Swap();
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::DestroyTexture(LayerSlot &slot)
{
	// invalidate Texture object
	if (slot.TextureObject.Type() == tvtObject) {
		slot.TextureObject.AsObjectClosureNoAddRef().Invalidate(0, nullptr, nullptr, slot.TextureObject.AsObjectNoAddRef());
	}
	slot.TextureObject.Clear();
	slot.TextureInstance = nullptr;
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::CreateTexture(LayerSlot &slot)
{
	if (!slot.TextureInstance && TextureClass) {
		tjs_int w, h;
		if (slot.Manager->GetPrimaryLayerSize(w, h) && w > 0 && h > 0) {
			iTJSDispatch2 *newobj = nullptr;
			try {
				tTJSVariant param_w = w;
				tTJSVariant param_h = h;
				tTJSVariant *pparam[2] = { &param_w, &param_h };
				if (TJS_FAILED(TextureClass->CreateNew(0, nullptr, nullptr, &newobj, 2, pparam, TextureClass)))
					TVPThrowExceptionMessage(TVPInternalError, TJS_W("tTJSNI_Texture::Construct"));
				slot.TextureObject = tTJSVariant(newobj, newobj);
			} catch (...) {
				if (newobj) newobj->Release();
				throw;
			}
			if (newobj) newobj->Release();

			// extract interface
			if (slot.TextureObject.Type() == tvtObject) {
				tTJSVariantClosure clo = slot.TextureObject.AsObjectClosureNoAddRef();
				if (clo.Object) {
					if (TJS_FAILED(clo.Object->NativeInstanceSupport(TJS_NIS_GETINSTANCE,
							tTJSNC_Texture::ClassID, (iTJSNativeInstance**)&slot.TextureInstance))) {
						slot.TextureInstance = nullptr;
						TVPThrowExceptionMessage(TVPCannotRetriveInstance, TJS_W("texture"));
					}
				}
			}

			slot.UpdateRect.Resize(w, h);
			if (LayerSlots.size() == 1)
				inherited::RequestInvalidation(tTVPRect(0, 0, DestRect.get_width(), DestRect.get_height()));
			else
				slot.Manager->RequestInvalidation(tTVPRect(0, 0, w, h));
		}
	}
}

//---------------------------------------------------------------------------
//---------------------------------------------------------------------------
// DestRect はウィンドウの inner サイズ (論理サーフェス) 座標で来る。 GL 側は
// glViewport も dialog も実フレームバッファ基準なので、 両者が食い違う環境
// (常にフルスクリーンで実フレームバッファがディスプレイ解像度になる PS5 等)
// では実サイズへ換算してから使う。 一致する環境では素通し。
//---------------------------------------------------------------------------
tTVPRect tTVPSDLOGLDrawDevice::ToPhysicalRect(const tTVPRect &r, int physW, int physH) const
{
	if (!NIWindow) return r;
	return TVPScaleRectToSurface(r, NIWindow->GetInnerWidth(),
	                             NIWindow->GetInnerHeight(), physW, physH);
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::SetPosition(GLfloat *position, const tTVPRect &rect, int w, int h) const
{
	tTVPRect dr = ToPhysicalRect(rect, w, h);
	int w2 = w / 2;
	int h2 = h / 2;
	float left   = (float)(dr.left   - w2) / w2;
	float bottom = (float)(dr.bottom - h2) / h2;
	float right  = (float)(dr.right  - w2) / w2;
	float top    = (float)(dr.top    - h2) / h2;

	position[0] = left;  position[1] = -bottom; // left top
	position[2] = left;  position[3] = -top;    // left bottom
	position[4] = right; position[5] = -bottom; // right top
	position[6] = right; position[7] = -top;    // right bottom
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::InitPosition()
{
	int w, h;
	GLContext->GetSurfaceSize(&w, &h);

	if (SurfaceWidth != w || SurfaceHeight != h) {
		if (!LayerSlots.empty() && w >= 2 && h >= 2)
			SetPosition(LayerSlots.front().Position, DestRect, w, h);

		SurfaceWidth = w;
		SurfaceHeight = h;
	}
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::DrawExtraLayers(bool below)
{
	if (SurfaceWidth < 2 || SurfaceHeight < 2) return;
	for (size_t i = 1; i < LayerSlots.size(); ++i) {
		auto &slot = LayerSlots[i];
		auto *texture = slot.TextureInstance;
		const auto &view = slot.View;
		if (!texture || !view.Visible || (view.Order < 0) != below) continue;

		SetPosition(slot.Position, view.Rect, SurfaceWidth, SurfaceHeight);
		auto *glTexture = texture->GetTexture();
		glTexture->setStretchType(view.Nearest ? GL_NEAREST : GL_LINEAR);
		// ltAddAlpha pixels already have alpha applied to RGB.
		TextureDrawer.DrawTexture(glTexture, SurfaceWidth, SurfaceHeight, slot.Position,
			texture->GetWidth(), texture->GetHeight(), true, true);
	}
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::InitContext(void *nativeWindow)
{
	GLContext = iTVPGLContext::GetContext(nativeWindow);

	for (auto &slot : LayerSlots) CreateTexture(slot);
	TextureDrawer.Init();

#ifdef KRKRZ_HAS_ELEMENTS
	// GL context 生存中だけ存在する dialog renderer を DrawDevice 自身が所有し、
	// iTVPDialogRendererHost (this) として manager に登録 (DoneContext で解除)。
	DialogRenderer = std::make_unique<tTVPOGLDialogRenderer>(this);
	tTVPElementsDialogManager::Instance().RegisterDialogHost(this, this);
#endif

	// Context コンテキスト作成時コールバック
	if (Self) {
		static ttstr eventname(TJS_W("onInit"));
		TVPPostEvent(Self, Self, eventname, 0, TVP_EPT_IMMEDIATE, 0, nullptr);
	}
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::DoneContext()
{
	if (!GLContext) return;

	GLContext->MakeCurrent();

	// Context コンテキスト破棄前コールバック
	if (Self) {
		static ttstr eventname(TJS_W("onDone"));
		TVPPostEvent(Self, Self, eventname, 0, TVP_EPT_IMMEDIATE, 0, nullptr);
	}

#ifdef KRKRZ_HAS_ELEMENTS
	// GL リソース付き dialog renderer を context 解放前に破棄する。host 登録解除
	// (この device のダイアログ teardown) を renderer 破棄前に行う。
	tTVPElementsDialogManager::Instance().UnregisterDialogHost(this);
	DialogRenderer.reset();
#endif

	for (auto &slot : LayerSlots) DestroyTexture(slot);
	// ビューポート壁紙テクスチャを context 解放前に破棄。
	mWallpaperCache.Release();
	TextureDrawer.Done();

	if (GLContext) {
		GLContext->Release();
		GLContext = nullptr;
	}
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::Destruct()
{
	DoneContext();
	WindowObject.Clear();
	if (Owner) Owner->Release(); Owner = nullptr;
	if (Self) Self->Release(); Self = nullptr;
	if (TextureClass) TextureClass->Release(); TextureClass = nullptr;
	inherited::Destruct();
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::SetWindowInterface(iTVPWindow * window)
{
	inherited::SetWindowInterface(window);
	if (Owner) Owner->Release();
	Owner = Window->GetWindowDispatch();
	WindowObject = tTJSVariant(Owner, Owner);

	// GLES 初期化用処理 - 初回接続時に初期化
	if (TJS_FAILED(Owner->NativeInstanceSupport(TJS_NIS_GETINSTANCE,
			tTJSNC_Window::ClassID, (iTJSNativeInstance**)&NIWindow))) {
		NIWindow = nullptr;
		TVPThrowExceptionMessage(TVPSpecifyWindow);
	}

	void *nativeWindow = NIWindow->GetForm()->NativeWindowHandle();
	iTVPGLContext *context = iTVPGLContext::GetContext(nativeWindow);
	if (context) {
		context->MakeCurrent();
		InitGLES();
		context->Release();
	}
}

//---------------------------------------------------------------------------
tTVPSDLOGLDrawDevice::LayerSlot *tTVPSDLOGLDrawDevice::FindLayerSlot(iTVPLayerManager *manager)
{
	for (auto &slot : LayerSlots) {
		if (slot.Manager == manager) return &slot;
	}
	return nullptr;
}

//---------------------------------------------------------------------------
static void InvalidatePrimary(iTVPLayerManager *manager)
{
	tjs_int w, h;
	if (manager->GetPrimaryLayerSize(w, h))
		manager->RequestInvalidation(tTVPRect(0, 0, w, h));
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::AddLayerManager(iTVPLayerManager * manager)
{
	LayerSlots.emplace_back();
	try {
		inherited::AddLayerManager(manager);
	} catch (...) {
		LayerSlots.pop_back();
		throw;
	}
	LayerSlots.back().Manager = manager;

	if (LayerSlots.size() == 1) {
		manager->SetDesiredLayerType(ltOpaque);
		SurfaceWidth = 0;
	} else {
		manager->SetDesiredLayerType(ltAddAlpha);
		if (LayerSlots.size() == 2) {
			// Repaint the main primary premultiplied (like Direct2D): the map shows through, and additive pixels (alpha 0,
			// colour set; e.g. glyphs some titles draw) stay visible
			auto *main = LayerSlots.front().Manager;
			main->SetDesiredLayerType(ltAddAlpha);
			InvalidatePrimary(main);
		}
		InvalidatePrimary(manager);
	}
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::RemoveLayerManager(iTVPLayerManager * manager)
{
	auto *slot = FindLayerSlot(manager);
	if (!slot) {
		inherited::RemoveLayerManager(manager);
		return;
	}

	const bool wasMain = slot == &LayerSlots.front();
	if (GLContext) GLContext->MakeCurrent();
	DestroyTexture(*slot);
	LayerSlots.erase(LayerSlots.begin() + (slot - LayerSlots.data()));
	inherited::RemoveLayerManager(manager);

	if (wasMain) SurfaceWidth = 0;
	if (!LayerSlots.empty() && (wasMain || LayerSlots.size() == 1)) {
		auto *main = LayerSlots.front().Manager;
		main->SetDesiredLayerType(LayerSlots.size() == 1 ? ltOpaque : ltAddAlpha);
		InvalidatePrimary(main);
	}
	if (Window) Window->RequestUpdate();
}

//---------------------------------------------------------------------------
void tTVPSDLOGLDrawDevice::SetPrimaryView(tTJSNI_BaseLayer *layer, const tTVPRect &rect,
	bool visible, bool nearest, int order)
{
	auto *slot = layer ? FindLayerSlot(layer->GetManager()) : nullptr;
	if (!slot || slot->Manager->GetPrimaryLayer() != layer)
		TVPThrowExceptionMessage(TJS_W("setPrimaryView requires a primary Layer of this draw device"));

	slot->View = {rect, visible, nearest, order};
	if (Window) Window->RequestUpdate();
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::SetTargetWindow(HWND wnd, bool is_main)
{
	if (!GLContext || (void*)wnd != GLContext->NativeWindow()) {
		DoneContext();
		if (wnd) {
			InitContext((void*)wnd);
		}
	}
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::SetDestRectangle(const tTVPRect & rect)
{
	inherited::SetDestRectangle(rect);
	SurfaceWidth = 0;
	SurfaceHeight = 0;
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::NotifyLayerResize(iTVPLayerManager * manager)
{
	inherited::NotifyLayerResize(manager);
	auto *slot = FindLayerSlot(manager);
	if (!GLContext || !slot) return;

	tjs_int w, h;
	if (!manager->GetPrimaryLayerSize(w, h)) return;

	GLContext->MakeCurrent();
	// Keep layered textures at their image size so linear sampling cannot reach stale edge pixels.
	if (LayerSlots.size() == 1 && slot->TextureInstance && slot->TextureInstance->Resize(w, h)) {
		slot->UpdateRect.Resize(w, h);
	} else {
		DestroyTexture(*slot);
		CreateTexture(*slot);
	}
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::NotifyLayerImageChange(iTVPLayerManager * manager)
{
	if (Window && FindLayerSlot(manager)) Window->RequestUpdate();
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::RequestInvalidation(const tTVPRect &rect)
{
	inherited::RequestInvalidation(rect);
	for (size_t i = 1; i < LayerSlots.size(); ++i)
		InvalidatePrimary(LayerSlots[i].Manager);
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::StartBitmapCompletion(iTVPLayerManager * manager)
{
	auto *slot = FindLayerSlot(manager);
	if (!slot) return;
	// A primary can be attached after the GL context was created.
	if (GLContext && LayerSlots.size() > 1 && !slot->TextureInstance) {
		GLContext->MakeCurrent();
		CreateTexture(*slot);
	}
	slot->UpdateRect.Clear();
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::NotifyBitmapCompleted(iTVPLayerManager * manager,
	tjs_int x, tjs_int y, const void * bits, const BITMAPINFO * bmpinfo,
	const tTVPRect &cliprect, tTVPLayerType type, tjs_int opacity)
{
	auto *slot = FindLayerSlot(manager);
	if (!slot || !slot->TextureInstance) return;

	int _width  = bmpinfo->bmiHeader.biWidth;
	int _height = bmpinfo->bmiHeader.biHeight;
	int _pitch  = bmpinfo->bmiHeader.biSizeImage / _height;

	int src_w = cliprect.get_width();
	int src_h = cliprect.get_height();

	tjs_int w, h;
	if (!manager->GetPrimaryLayerSize(w, h)) return;
	if (!(x < 0 || y < 0 ||
			x + src_w > w ||
			y + src_h > h) &&
		!(cliprect.left < 0 || cliprect.top < 0 ||
			cliprect.right > _width ||
			cliprect.bottom > _height))
	{
		// bitmapinfo で表された cliprect の領域を x,y にコピーする
		long src_y = cliprect.top;
		long src_x = cliprect.left;
		const tjs_uint8 * src_p = (const tjs_uint8 *)bits;
		long src_pitch;

		if (_height < 0) {
			// bottom-down
			src_pitch = _pitch;
		} else {
			// bottom-up
			src_pitch = -_pitch;
			src_p += _pitch * (_height - 1);
		}

		slot->UpdateRect.Update(slot->TextureInstance, x, y, src_w, src_h, src_p, src_pitch, src_x, src_y);
	}
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::EndBitmapCompletion(iTVPLayerManager * manager)
{
	auto *slot = FindLayerSlot(manager);
	if (slot && slot->TextureInstance) {
		slot->UpdateRect.RenderToTexture(slot->TextureInstance);
	}
}

//---------------------------------------------------------------------------
//  VideoOverlay Support
//---------------------------------------------------------------------------
// overlay 動画 presenter host (pull 型)。単一スロットで最後に登録した 1 つを保持する。
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::AddVideoPresenter( iTVPGLVideoPresenter * presenter )
{
	if( !presenter ) return;
	VideoPresenter = presenter;
}
void TJS_INTF_METHOD tTVPSDLOGLDrawDevice::RemoveVideoPresenter( iTVPGLVideoPresenter * presenter )
{
	if( VideoPresenter == presenter ) VideoPresenter = nullptr;
}

bool tTVPSDLOGLDrawDevice::ShowVideo()
{
	// presenter 稼働中は動画のみを描く。フレーム保持と GLTexture 管理は presenter 側
	// (GLVideoPresenter.cpp) が行い、ここでは描画スレッド (GL context current) から pull する。
	// overlay の Visible=false (WINVER 仕様: 既定 false) の間は画面を占有せず、false を返して
	// 通常のゲーム描画へ戻す。WINVER が RenderVideoFrame 内で Visible を判定するのと等価。
	// 再生矩形が指定されている (画面を覆わない) ときも false を返し、Show() がゲーム画面を
	// 描いてから RenderPartialVideo() で動画を重ねる。
	if( !VideoPresenter || !VideoPresenter->IsVisible() || !VideoPresenter->CoversScreen() ) return false;
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	VideoPresenter->RenderVideoFrame(MakeVideoContext());
	return true;
}

tTVPGLVideoPresenterContext tTVPSDLOGLDrawDevice::MakeVideoContext()
{
	tTVPGLVideoPresenterContext ctx;
	ctx.TextureDrawer = &TextureDrawer;
	ctx.TargetWidth   = SurfaceWidth;
	ctx.TargetHeight  = SurfaceHeight;
	ctx.DestRect      = ToPhysicalRect(DestRect, SurfaceWidth, SurfaceHeight);
	{	tjs_int sw = 0, sh = 0; GetSrcSize( sw, sh ); ctx.SrcWidth = sw; ctx.SrcHeight = sh; }
	return ctx;
}

void tTVPSDLOGLDrawDevice::RenderPartialVideo()
{
	if( !VideoPresenter || !VideoPresenter->IsVisible() || VideoPresenter->CoversScreen() ) return;
	VideoPresenter->RenderVideoFrame(MakeVideoContext());
}

void tTVPSDLOGLDrawDevice::SetWaitVSync(bool enable)
{
	if (GLContext) {
		GLContext->SetWaitVSync(enable);
	}
}

//---------------------------------------------------------------------------
// tTJSNI_SDLOGLDrawDevice : SDLOGLDrawDevice TJS native class
//---------------------------------------------------------------------------
tjs_uint32 tTJSNC_SDLOGLDrawDevice::ClassID = (tjs_uint32)-1;
tTJSNC_SDLOGLDrawDevice::tTJSNC_SDLOGLDrawDevice() :
	tTJSNativeClass(TJS_W("SDLOGLDrawDevice"))
{
	// register native methods/properties
	TJS_BEGIN_NATIVE_MEMBERS(SDLOGLDrawDevice)
	TJS_DECL_EMPTY_FINALIZE_METHOD
//----------------------------------------------------------------------
// constructor/methods
//----------------------------------------------------------------------
TJS_BEGIN_NATIVE_CONSTRUCTOR_DECL(/*var.name*/_this, /*var.type*/tTJSNI_SDLOGLDrawDevice,
	/*TJS class name*/SDLOGLDrawDevice)
{
	return TJS_S_OK;
}
TJS_END_NATIVE_CONSTRUCTOR_DECL(/*TJS class name*/SDLOGLDrawDevice)
//----------------------------------------------------------------------

TJS_BEGIN_NATIVE_METHOD_DECL(setPrimaryView)
{
	TJS_GET_NATIVE_INSTANCE(_this, tTJSNI_SDLOGLDrawDevice);
	if (numparams < 8) return TJS_E_BADPARAMCOUNT;

	auto *layer = static_cast<tTJSNI_BaseLayer *>(TJSGetNativeInstance(tTJSNC_Layer::ClassID, param[0]));
	_this->GetDevice()->SetPrimaryView(layer,
		tTVPRect(*param[1], *param[2], *param[3], *param[4]),
		(tjs_int)*param[5] != 0, (tjs_int)*param[6] != 0, (tjs_int)*param[7]);
	return TJS_S_OK;
}
TJS_END_NATIVE_METHOD_DECL(setPrimaryView)
//----------------------------------------------------------------------
TJS_BEGIN_NATIVE_METHOD_DECL(recreate)
{
	// Resizing already updates the textures through NotifyLayerResize.
	return TJS_S_OK;
}
TJS_END_NATIVE_METHOD_DECL(recreate)
//----------------------------------------------------------------------

//----------------------------------------------------------------------
// properties
//----------------------------------------------------------------------
TJS_BEGIN_NATIVE_PROP_DECL(interface)
{
	TJS_BEGIN_NATIVE_PROP_GETTER
	{
		TJS_GET_NATIVE_INSTANCE(/*var. name*/_this, /*var. type*/tTJSNI_SDLOGLDrawDevice);
		*result = reinterpret_cast<tjs_int64>(_this->GetDevice());
		return TJS_S_OK;
	}
	TJS_END_NATIVE_PROP_GETTER

	TJS_DENY_NATIVE_PROP_SETTER
}
TJS_END_NATIVE_PROP_DECL(interface)
//----------------------------------------------------------------------
TJS_BEGIN_NATIVE_PROP_DECL(window)
{
	TJS_BEGIN_NATIVE_PROP_GETTER
	{
		TJS_GET_NATIVE_INSTANCE(/*var. name*/_this, /*var. type*/tTJSNI_SDLOGLDrawDevice);
		*result = _this->GetDevice()->GetWindowObject();
		return TJS_S_OK;
	}
	TJS_END_NATIVE_PROP_GETTER

	TJS_DENY_NATIVE_PROP_SETTER
}
TJS_END_NATIVE_PROP_DECL(window)
//----------------------------------------------------------------------
// overlay 動画 presenter の登録口 (iTVPGLVideoPresenterHost) をポインタ値として公開する
// (WINVER の videoPresenterHost / SDL の sdlVideoPresenterHost と同じ規約)。
TJS_BEGIN_NATIVE_PROP_DECL(glVideoPresenterHost)
{
	TJS_BEGIN_NATIVE_PROP_GETTER
	{
		TJS_GET_NATIVE_INSTANCE(/*var. name*/_this, /*var. type*/tTJSNI_SDLOGLDrawDevice);
		iTVPGLVideoPresenterHost * host = static_cast<iTVPGLVideoPresenterHost*>(_this->GetDevice());
		*result = reinterpret_cast<tjs_int64>(host);
		return TJS_S_OK;
	}
	TJS_END_NATIVE_PROP_GETTER

	TJS_DENY_NATIVE_PROP_SETTER
}
TJS_END_NATIVE_PROP_DECL(glVideoPresenterHost)
//----------------------------------------------------------------------
// ビューポート余白 (背景色 + 壁紙) の登録口 (iTVPViewportBackgroundHost) を
// ポインタ値として公開する (videoPresenterHost と同じ規約)。 Window はこの
// プロパティを読み、非 0 のときだけ余白設定を push する。
TJS_BEGIN_NATIVE_PROP_DECL(viewportBackgroundHost)
{
	TJS_BEGIN_NATIVE_PROP_GETTER
	{
		TJS_GET_NATIVE_INSTANCE(/*var. name*/_this, /*var. type*/tTJSNI_SDLOGLDrawDevice);
		iTVPViewportBackgroundHost * host =
			static_cast<iTVPViewportBackgroundHost*>(_this->GetDevice());
		*result = reinterpret_cast<tjs_int64>(host);
		return TJS_S_OK;
	}
	TJS_END_NATIVE_PROP_GETTER

	TJS_DENY_NATIVE_PROP_SETTER
}
TJS_END_NATIVE_PROP_DECL(viewportBackgroundHost)
//----------------------------------------------------------------------
#ifdef KRKRZ_HAS_ELEMENTS
// Elements ダイアログ overlay の描画アダプタ提供口 (iTVPDialogRendererHost) を
// ポインタ値として公開する (videoPresenterHost と同じ規約)。GL context 未生成時は
// GetDialogRenderer() が nullptr を返す (host ポインタ自体は非 0)。
TJS_BEGIN_NATIVE_PROP_DECL(dialogRendererHost)
{
	TJS_BEGIN_NATIVE_PROP_GETTER
	{
		TJS_GET_NATIVE_INSTANCE(/*var. name*/_this, /*var. type*/tTJSNI_SDLOGLDrawDevice);
		iTVPDialogRendererHost * host = static_cast<iTVPDialogRendererHost*>(_this->GetDevice());
		*result = reinterpret_cast<tjs_int64>(host);
		return TJS_S_OK;
	}
	TJS_END_NATIVE_PROP_GETTER

	TJS_DENY_NATIVE_PROP_SETTER
}
TJS_END_NATIVE_PROP_DECL(dialogRendererHost)
#endif
//----------------------------------------------------------------------
	TJS_END_NATIVE_MEMBERS
}
//---------------------------------------------------------------------------
iTJSNativeInstance *tTJSNC_SDLOGLDrawDevice::CreateNativeInstance()
{
	return new tTJSNI_SDLOGLDrawDevice();
}
//---------------------------------------------------------------------------

//---------------------------------------------------------------------------
tTJSNI_SDLOGLDrawDevice::tTJSNI_SDLOGLDrawDevice()
{
	Device = NULL;
}
//---------------------------------------------------------------------------
tTJSNI_SDLOGLDrawDevice::~tTJSNI_SDLOGLDrawDevice()
{
	if (Device) Device->Destruct(), Device = NULL;
}
//---------------------------------------------------------------------------
tjs_error TJS_INTF_METHOD
	tTJSNI_SDLOGLDrawDevice::Construct(tjs_int numparams, tTJSVariant **param,
		iTJSDispatch2 *tjs_obj)
{
	Device = new tTVPSDLOGLDrawDevice(tjs_obj);
	return TJS_S_OK;
}
//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTJSNI_SDLOGLDrawDevice::Invalidate()
{
	if (Device) Device->Destruct(), Device = NULL;
}
//---------------------------------------------------------------------------
