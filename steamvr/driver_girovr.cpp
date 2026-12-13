// Giro VR - driver SteamVR
// Cria um óculos (HMD) virtual cuja orientação vem do giroscópio do celular,
// recebida por UDP do servidor do Giro VR (6 doubles: x, y, z, yaw, pitch, roll em graus).
// Modo "tela virtual": o SteamVR entrega cada quadro pronto (os dois olhos lado a lado)
// direto ao driver (IVRVirtualDisplay). O driver converte em JPEG e entrega ao servidor
// do Giro VR por TCP local (127.0.0.1:4244), que repassa ao celular. Sem janela no monitor.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>
#include <objidl.h>

#include <openvr_driver.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

using namespace vr;

static const char *kSecao = "driver_girovr";

// ---------------------------------------------------------------------------
// Orientação recebida do celular
// ---------------------------------------------------------------------------
struct Orientacao
{
	std::mutex m;
	double yaw = 0, pitch = 0, roll = 0;
	std::atomic<long long> ultimaLeitura{ 0 };
};
static Orientacao g_ori;

// Mão virtual (ponteiro dos menus): estado mandado pelo servidor do Giro VR
// bit 0 = botão A do controle apertado (vira o gatilho da mão)
// bit 1 = ponteiro ligado (mão "conectada")
static std::atomic< uint32_t > g_maoFlags{ 0 };

// Modo "ponto no centro": a mão virtual fica sempre ligada, presa na cabeça e
// apontando reto para frente (o raio cai no centro da visão). O A é o clique.
// Não há botão para ligar/desligar o ponteiro.
static std::atomic< bool > g_modoCentro{ false };
// desenha um pontinho no centro de cada olho na imagem mandada ao celular
static std::atomic< bool > g_pontoCentro{ false };

// Estado do controle do Xbox (XInput) mandado pelo servidor do Giro VR
struct EstadoPad
{
	std::mutex m;
	uint16_t botoes = 0;
	uint8_t lt = 0, rt = 0;
	int16_t lx = 0, ly = 0, rx = 0, ry = 0;
	std::atomic< long long > ultimo{ 0 };
};
static EstadoPad g_pad;

static long long agoraMs()
{
	return std::chrono::duration_cast< std::chrono::milliseconds >(
		std::chrono::steady_clock::now().time_since_epoch() ).count();
}

static void registrar( const char *msg )
{
	if ( VRDriverLog() )
		VRDriverLog()->Log( msg );
}

static HmdQuaternion_t eixoAngulo( double ax, double ay, double az, double graus )
{
	const double r = graus * 3.14159265358979323846 / 180.0 * 0.5;
	const double s = std::sin( r );
	HmdQuaternion_t q;
	q.w = std::cos( r );
	q.x = ax * s;
	q.y = ay * s;
	q.z = az * s;
	return q;
}

static HmdQuaternion_t mult( const HmdQuaternion_t &a, const HmdQuaternion_t &b );

// rotaciona o vetor v pelo quatérnio q
static void girar( const HmdQuaternion_t &q, const double v[ 3 ], double out[ 3 ] )
{
	// t = 2 * cross(q.xyz, v); out = v + w*t + cross(q.xyz, t)
	double tx = 2 * ( q.y * v[ 2 ] - q.z * v[ 1 ] );
	double ty = 2 * ( q.z * v[ 0 ] - q.x * v[ 2 ] );
	double tz = 2 * ( q.x * v[ 1 ] - q.y * v[ 0 ] );
	out[ 0 ] = v[ 0 ] + q.w * tx + ( q.y * tz - q.z * ty );
	out[ 1 ] = v[ 1 ] + q.w * ty + ( q.z * tx - q.x * tz );
	out[ 2 ] = v[ 2 ] + q.w * tz + ( q.x * ty - q.y * tx );
}

static HmdQuaternion_t rotacaoCabeca()
{
	double yaw, pitch, roll;
	{
		std::lock_guard< std::mutex > l( g_ori.m );
		yaw = g_ori.yaw;
		pitch = g_ori.pitch;
		roll = g_ori.roll;
	}
	// SteamVR: Y para cima, -Z para frente.
	// virar à direita = giro negativo em Y; olhar para cima = giro positivo em X;
	// inclinar para a direita = giro negativo em Z.
	return mult( mult( eixoAngulo( 0, 1, 0, -yaw ), eixoAngulo( 1, 0, 0, pitch ) ), eixoAngulo( 0, 0, 1, -roll ) );
}

static HmdQuaternion_t mult( const HmdQuaternion_t &a, const HmdQuaternion_t &b )
{
	HmdQuaternion_t q;
	q.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
	q.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
	q.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
	q.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
	return q;
}

// ---------------------------------------------------------------------------
// Tela do óculos (virtual): dois olhos lado a lado, sem distorção
// ---------------------------------------------------------------------------
class TelaGiro : public IVRDisplayComponent
{
public:
	int32_t janelaX = 0, janelaY = 0;
	uint32_t janelaL = 1920, janelaA = 864;
	uint32_t renderL = 1344, renderA = 1210;
	float tanH = 1.0f, tanV = 0.9f;

	void GetWindowBounds( int32_t *pnX, int32_t *pnY, uint32_t *pnWidth, uint32_t *pnHeight ) override
	{
		*pnX = janelaX;
		*pnY = janelaY;
		*pnWidth = janelaL;
		*pnHeight = janelaA;
	}
	bool IsDisplayOnDesktop() override { return false; }
	bool IsDisplayRealDisplay() override { return false; }
	void GetRecommendedRenderTargetSize( uint32_t *pnWidth, uint32_t *pnHeight ) override
	{
		*pnWidth = renderL;
		*pnHeight = renderA;
	}
	void GetEyeOutputViewport( EVREye eEye, uint32_t *pnX, uint32_t *pnY, uint32_t *pnWidth, uint32_t *pnHeight ) override
	{
		*pnY = 0;
		*pnWidth = janelaL / 2;
		*pnHeight = janelaA;
		*pnX = ( eEye == Eye_Left ) ? 0 : janelaL / 2;
	}
	void GetProjectionRaw( EVREye, float *pfLeft, float *pfRight, float *pfTop, float *pfBottom ) override
	{
		*pfLeft = -tanH;
		*pfRight = tanH;
		*pfTop = -tanV;
		*pfBottom = tanV;
	}
	DistortionCoordinates_t ComputeDistortion( EVREye, float fU, float fV ) override
	{
		DistortionCoordinates_t c{};
		c.rfRed[ 0 ] = c.rfGreen[ 0 ] = c.rfBlue[ 0 ] = fU;
		c.rfRed[ 1 ] = c.rfGreen[ 1 ] = c.rfBlue[ 1 ] = fV;
		return c;
	}
	bool ComputeInverseDistortion( HmdVector2_t *, EVREye, uint32_t, float, float ) override { return false; }
};

// ---------------------------------------------------------------------------
// Tela virtual: recebe o quadro do SteamVR, vira JPEG e manda por TCP local
// ---------------------------------------------------------------------------
class TelaVirtualGiro : public IVRVirtualDisplay
{
public:
	// configuração
	int portaVideo = 4244;
	int larguraJpeg = 1600;
	float qualidadeJpeg = 0.75f;

	// D3D11
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	ID3D11Texture2D *copia = nullptr;
	UINT copiaL = 0, copiaA = 0;
	DXGI_FORMAT copiaFmt = DXGI_FORMAT_UNKNOWN;
	std::map< uint64_t, ID3D11Texture2D * > texturas;

	// quadro em memória para o codificador
	std::mutex m;
	std::condition_variable cv;
	std::vector< uint8_t > pixels;
	UINT pixL = 0, pixA = 0;
	bool pixBgra = false;
	bool quadroNovo = false;
	std::atomic< bool > codificando{ false };

	// rede
	std::atomic< bool > rodando{ false };
	std::atomic< SOCKET > cliente{ INVALID_SOCKET };
	SOCKET escuta = INVALID_SOCKET;
	std::thread threadRede, threadJpeg;

	// sincronismo (60 Hz)
	std::chrono::steady_clock::time_point inicio = std::chrono::steady_clock::now();
	const double periodo = 1.0 / 60.0;

	void iniciar()
	{
		rodando = true;
		threadRede = std::thread( [ this ]() { lacoRede(); } );
		threadJpeg = std::thread( [ this ]() { lacoJpeg(); } );
	}

	void parar()
	{
		rodando = false;
		cv.notify_all();
		if ( escuta != INVALID_SOCKET ) { closesocket( escuta ); escuta = INVALID_SOCKET; }
		SOCKET c = cliente.exchange( INVALID_SOCKET );
		if ( c != INVALID_SOCKET ) closesocket( c );
		if ( threadRede.joinable() ) threadRede.join();
		if ( threadJpeg.joinable() ) threadJpeg.join();
		for ( auto &t : texturas ) if ( t.second ) t.second->Release();
		texturas.clear();
		if ( copia ) { copia->Release(); copia = nullptr; }
		if ( ctx ) { ctx->Release(); ctx = nullptr; }
		if ( dev ) { dev->Release(); dev = nullptr; }
	}

	void lacoRede()
	{
		escuta = socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
		if ( escuta == INVALID_SOCKET ) return;
		BOOL sim = TRUE;
		setsockopt( escuta, SOL_SOCKET, SO_REUSEADDR, (const char *)&sim, sizeof( sim ) );
		sockaddr_in end{};
		end.sin_family = AF_INET;
		end.sin_port = htons( (u_short)portaVideo );
		end.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
		if ( bind( escuta, (sockaddr *)&end, sizeof( end ) ) != 0 || listen( escuta, 1 ) != 0 )
		{
			registrar( "[girovr] porta de video ocupada" );
			return;
		}
		registrar( "[girovr] aguardando o servidor do Giro VR na porta de video" );
		while ( rodando )
		{
			SOCKET c = accept( escuta, nullptr, nullptr );
			if ( c == INVALID_SOCKET ) continue;
			BOOL nd = TRUE;
			setsockopt( c, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof( nd ) );
			SOCKET velho = cliente.exchange( c );
			if ( velho != INVALID_SOCKET ) closesocket( velho );
			registrar( "[girovr] servidor do Giro VR conectado" );
		}
	}

	bool enviarTudo( SOCKET c, const char *d, int n )
	{
		while ( n > 0 )
		{
			int e = send( c, d, n, 0 );
			if ( e <= 0 ) return false;
			d += e; n -= e;
		}
		return true;
	}

	// ---------- IVRVirtualDisplay ----------
	void Present( const PresentInfo_t *info, uint32_t ) override
	{
		if ( cliente.load() == INVALID_SOCKET || codificando.load() ) return; // ninguém vendo, ou ainda codificando
		if ( !dev )
		{
			D3D_FEATURE_LEVEL nivel;
			if ( FAILED( D3D11CreateDevice( nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
					 D3D11_SDK_VERSION, &dev, &nivel, &ctx ) ) )
			{
				registrar( "[girovr] falha ao criar D3D11" );
				dev = nullptr; ctx = nullptr;
				return;
			}
		}
		ID3D11Texture2D *tex = nullptr;
		auto it = texturas.find( info->backbufferTextureHandle );
		if ( it != texturas.end() ) tex = it->second;
		else
		{
			if ( FAILED( dev->OpenSharedResource( (HANDLE)(uintptr_t)info->backbufferTextureHandle,
					 __uuidof( ID3D11Texture2D ), (void **)&tex ) ) )
				return;
			texturas[ info->backbufferTextureHandle ] = tex;
		}
		D3D11_TEXTURE2D_DESC d;
		tex->GetDesc( &d );
		bool bgra;
		switch ( d.Format )
		{
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			bgra = false; break;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			bgra = true; break;
		default:
		{
			static bool avisou = false;
			if ( !avisou ) { avisou = true; char b[ 96 ]; snprintf( b, sizeof b, "[girovr] formato de imagem nao suportado: %d", (int)d.Format ); registrar( b ); }
			return;
		}
		}
		if ( !copia || copiaL != d.Width || copiaA != d.Height || copiaFmt != d.Format )
		{
			if ( copia ) { copia->Release(); copia = nullptr; }
			D3D11_TEXTURE2D_DESC c = d;
			c.MipLevels = 1; c.ArraySize = 1; c.SampleDesc.Count = 1; c.SampleDesc.Quality = 0;
			c.Usage = D3D11_USAGE_STAGING; c.BindFlags = 0; c.CPUAccessFlags = D3D11_CPU_ACCESS_READ; c.MiscFlags = 0;
			if ( FAILED( dev->CreateTexture2D( &c, nullptr, &copia ) ) ) { copia = nullptr; return; }
			copiaL = d.Width; copiaA = d.Height; copiaFmt = d.Format;
		}
		IDXGIKeyedMutex *km = nullptr;
		if ( SUCCEEDED( tex->QueryInterface( __uuidof( IDXGIKeyedMutex ), (void **)&km ) ) )
		{
			if ( km->AcquireSync( 0, 10 ) != S_OK ) { km->Release(); return; }
		}
		ctx->CopySubresourceRegion( copia, 0, 0, 0, 0, tex, 0, nullptr );
		if ( km ) { km->ReleaseSync( 0 ); km->Release(); }

		D3D11_MAPPED_SUBRESOURCE map;
		if ( FAILED( ctx->Map( copia, 0, D3D11_MAP_READ, 0, &map ) ) ) return;
		{
			std::lock_guard< std::mutex > l( m );
			pixL = d.Width; pixA = d.Height; pixBgra = bgra;
			pixels.resize( (size_t)pixL * pixA * 4 );
			for ( UINT y = 0; y < pixA; y++ )
				std::memcpy( &pixels[ (size_t)y * pixL * 4 ], (const uint8_t *)map.pData + (size_t)y * map.RowPitch, (size_t)pixL * 4 );
			quadroNovo = true;
			codificando = true;
		}
		ctx->Unmap( copia, 0 );
		cv.notify_one();
	}

	void WaitForPresent() override
	{
		// espera o próximo "vsync" virtual de 60 Hz
		using namespace std::chrono;
		double t = duration< double >( steady_clock::now() - inicio ).count();
		double prox = ( std::floor( t / periodo ) + 1.0 ) * periodo;
		std::this_thread::sleep_for( duration< double >( prox - t ) );
	}

	bool GetTimeSinceLastVsync( float *pfSecondsSinceLastVsync, uint64_t *pulFrameCounter ) override
	{
		using namespace std::chrono;
		double t = duration< double >( steady_clock::now() - inicio ).count();
		uint64_t n = (uint64_t)( t / periodo );
		*pfSecondsSinceLastVsync = (float)( t - n * periodo );
		*pulFrameCounter = n;
		return true;
	}

	// ---------- JPEG (Windows Imaging Component) ----------
	void lacoJpeg()
	{
		CoInitializeEx( nullptr, COINIT_MULTITHREADED );
		IWICImagingFactory *wic = nullptr;
		if ( FAILED( CoCreateInstance( CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
				 IID_PPV_ARGS( &wic ) ) ) )
		{
			registrar( "[girovr] falha ao iniciar o codificador JPEG" );
			CoUninitialize();
			return;
		}
		std::vector< uint8_t > local;
		UINT qL = 0, qA = 0; bool bgra = false;
		while ( rodando )
		{
			{
				std::unique_lock< std::mutex > l( m );
				cv.wait( l, [ this ]() { return quadroNovo || !rodando; } );
				if ( !rodando ) break;
				local.swap( pixels );
				qL = pixL; qA = pixA; bgra = pixBgra;
				quadroNovo = false;
			}
			if ( g_pontoCentro.load() )
				desenharPonto( local.data(), qL, qA );
			std::vector< uint8_t > jpg;
			if ( codificar( wic, local.data(), qL, qA, bgra, jpg ) )
			{
				SOCKET c = cliente.load();
				if ( c != INVALID_SOCKET )
				{
					uint32_t n = (uint32_t)jpg.size();
					if ( !enviarTudo( c, (const char *)&n, 4 ) || !enviarTudo( c, (const char *)jpg.data(), (int)n ) )
					{
						SOCKET esperado = c;
						if ( cliente.compare_exchange_strong( esperado, INVALID_SOCKET ) ) closesocket( c );
					}
				}
			}
			codificando = false;
		}
		wic->Release();
		CoUninitialize();
	}

	// pontinho branco com borda escura no centro de cada olho (os dois olhos lado a lado)
	static void desenharPonto( uint8_t *px, UINT larg, UINT alt )
	{
		if ( !px || larg < 64 || alt < 64 ) return;
		int r = (int)( larg / 600 );                // raio do miolo branco
		if ( r < 3 ) r = 3;
		const int borda = r + ( r + 1 ) / 2;        // anel escuro em volta
		const int cy = (int)alt / 2;
		for ( int olho = 0; olho < 2; olho++ )
		{
			const int cx = (int)( larg / 4 + olho * ( larg / 2 ) );
			for ( int dy = -borda; dy <= borda; dy++ )
				for ( int dx = -borda; dx <= borda; dx++ )
				{
					int d2 = dx * dx + dy * dy;
					if ( d2 > borda * borda ) continue;
					int x = cx + dx, y = cy + dy;
					if ( x < 0 || y < 0 || x >= (int)larg || y >= (int)alt ) continue;
					uint8_t *q = px + ( (size_t)y * larg + x ) * 4;
					uint8_t c = ( d2 <= r * r ) ? 255 : 20;
					q[ 0 ] = q[ 1 ] = q[ 2 ] = c;
				}
		}
	}

	bool codificar( IWICImagingFactory *wic, uint8_t *dados, UINT larg, UINT alt, bool bgra, std::vector< uint8_t > &saida )
	{
		bool ok = false;
		IWICBitmap *bmp = nullptr; IWICBitmapScaler *esc = nullptr; IWICFormatConverter *conv = nullptr;
		IStream *st = nullptr; IWICBitmapEncoder *enc = nullptr; IWICBitmapFrameEncode *fr = nullptr; IPropertyBag2 *props = nullptr;
		UINT oL = larg, oA = alt;
		if ( larguraJpeg > 0 && (UINT)larguraJpeg < larg ) { oL = (UINT)larguraJpeg; oA = (UINT)( (double)alt * oL / larg + 0.5 ); }
		WICPixelFormatGUID f24 = GUID_WICPixelFormat24bppBGR;
		do
		{
			if ( FAILED( wic->CreateBitmapFromMemory( larg, alt, bgra ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat32bppRGBA,
					 larg * 4, larg * alt * 4, dados, &bmp ) ) ) break;
			if ( FAILED( wic->CreateBitmapScaler( &esc ) ) ) break;
			if ( FAILED( esc->Initialize( bmp, oL, oA, WICBitmapInterpolationModeLinear ) ) ) break;
			if ( FAILED( wic->CreateFormatConverter( &conv ) ) ) break;
			if ( FAILED( conv->Initialize( esc, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0,
					 WICBitmapPaletteTypeCustom ) ) ) break;
			if ( FAILED( CreateStreamOnHGlobal( nullptr, TRUE, &st ) ) ) break;
			if ( FAILED( wic->CreateEncoder( GUID_ContainerFormatJpeg, nullptr, &enc ) ) ) break;
			if ( FAILED( enc->Initialize( st, WICBitmapEncoderNoCache ) ) ) break;
			if ( FAILED( enc->CreateNewFrame( &fr, &props ) ) ) break;
			if ( props )
			{
				PROPBAG2 opt{};
				opt.pstrName = const_cast< LPOLESTR >( L"ImageQuality" );
				VARIANT v; VariantInit( &v ); v.vt = VT_R4; v.fltVal = qualidadeJpeg;
				props->Write( 1, &opt, &v );
			}
			if ( FAILED( fr->Initialize( props ) ) ) break;
			if ( FAILED( fr->SetSize( oL, oA ) ) ) break;
			if ( FAILED( fr->SetPixelFormat( &f24 ) ) ) break;
			if ( FAILED( fr->WriteSource( conv, nullptr ) ) ) break;
			if ( FAILED( fr->Commit() ) ) break;
			if ( FAILED( enc->Commit() ) ) break;
			STATSTG stat{};
			if ( FAILED( st->Stat( &stat, STATFLAG_NONAME ) ) ) break;
			LARGE_INTEGER zero{};
			st->Seek( zero, STREAM_SEEK_SET, nullptr );
			saida.resize( (size_t)stat.cbSize.QuadPart );
			ULONG lidos = 0;
			if ( FAILED( st->Read( saida.data(), (ULONG)saida.size(), &lidos ) ) ) break;
			saida.resize( lidos );
			ok = lidos > 0;
		} while ( false );
		if ( props ) props->Release();
		if ( fr ) fr->Release();
		if ( enc ) enc->Release();
		if ( st ) st->Release();
		if ( conv ) conv->Release();
		if ( esc ) esc->Release();
		if ( bmp ) bmp->Release();
		return ok;
	}
};

// ---------------------------------------------------------------------------
// O óculos
// ---------------------------------------------------------------------------
class OculosGiro : public ITrackedDeviceServerDriver
{
public:
	TelaGiro tela;
	TelaVirtualGiro telaVirtual;
	uint32_t indice = k_unTrackedDeviceIndexInvalid;
	std::atomic< bool > ativo{ false };
	std::thread threadPose;
	float alturaOlhos = 0.0f;

	OculosGiro()
	{
		IVRSettings *s = VRSettings();
		tela.janelaX = s->GetInt32( kSecao, "window_x" );
		tela.janelaY = s->GetInt32( kSecao, "window_y" );
		int32_t l = s->GetInt32( kSecao, "window_width" );
		int32_t a = s->GetInt32( kSecao, "window_height" );
		int32_t rl = s->GetInt32( kSecao, "render_width" );
		int32_t ra = s->GetInt32( kSecao, "render_height" );
		float fov = s->GetFloat( kSecao, "fov_horizontal" );
		alturaOlhos = s->GetFloat( kSecao, "eye_height" );
		int pv = s->GetInt32( kSecao, "porta_video" );
		int lj = s->GetInt32( kSecao, "jpeg_largura" );
		float qj = s->GetFloat( kSecao, "jpeg_qualidade" );
		if ( pv > 0 ) telaVirtual.portaVideo = pv;
		if ( lj > 0 ) telaVirtual.larguraJpeg = lj;
		if ( qj > 0.05f && qj <= 1.0f ) telaVirtual.qualidadeJpeg = qj;
		if ( l > 0 ) tela.janelaL = (uint32_t)l;
		if ( a > 0 ) tela.janelaA = (uint32_t)a;
		if ( rl > 0 ) tela.renderL = (uint32_t)rl;
		if ( ra > 0 ) tela.renderA = (uint32_t)ra;
		if ( fov < 30.0f || fov > 150.0f ) fov = 90.0f;
		tela.tanH = (float)std::tan( fov * 3.14159265358979323846 / 360.0 );
		// pixels quadrados: a altura acompanha a proporção de cada olho
		tela.tanV = tela.tanH * (float)tela.janelaA / (float)( tela.janelaL / 2 );
	}

	EVRInitError Activate( uint32_t unObjectId ) override
	{
		indice = unObjectId;
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer( indice );
		VRProperties()->SetStringProperty( c, Prop_ModelNumber_String, "Giro VR" );
		VRProperties()->SetStringProperty( c, Prop_ManufacturerName_String, "Giro VR" );
		VRProperties()->SetStringProperty( c, Prop_TrackingSystemName_String, "girovr" );
		VRProperties()->SetFloatProperty( c, Prop_UserIpdMeters_Float, 0.063f );
		VRProperties()->SetFloatProperty( c, Prop_DisplayFrequency_Float, 60.0f );
		VRProperties()->SetFloatProperty( c, Prop_UserHeadToEyeDepthMeters_Float, 0.0f );
		VRProperties()->SetFloatProperty( c, Prop_SecondsFromVsyncToPhotons_Float, 0.011f );
		VRProperties()->SetBoolProperty( c, Prop_IsOnDesktop_Bool, false );

		VRProperties()->SetBoolProperty( c, Prop_HasDisplayComponent_Bool, true );
		VRProperties()->SetBoolProperty( c, Prop_HasCameraComponent_Bool, false );
		VRProperties()->SetBoolProperty( c, Prop_HasDriverDirectModeComponent_Bool, false );
		VRProperties()->SetBoolProperty( c, Prop_HasVirtualDisplayComponent_Bool, true );
		VRProperties()->SetBoolProperty( c, Prop_ContainsProximitySensor_Bool, false );

		telaVirtual.iniciar();
		ativo = true;
		threadPose = std::thread( [ this ]() {
			while ( ativo )
			{
				VRServerDriverHost()->TrackedDevicePoseUpdated( indice, GetPose(), sizeof( DriverPose_t ) );
				std::this_thread::sleep_for( std::chrono::milliseconds( 4 ) );
			}
		} );
		registrar( "[girovr] oculos ativado" );
		return VRInitError_None;
	}

	void Deactivate() override
	{
		if ( ativo.exchange( false ) && threadPose.joinable() )
			threadPose.join();
		telaVirtual.parar();
		indice = k_unTrackedDeviceIndexInvalid;
	}

	void EnterStandby() override {}

	void *GetComponent( const char *nome ) override
	{
		if ( std::strcmp( nome, IVRDisplayComponent_Version ) == 0 )
			return &tela;
		if ( std::strcmp( nome, IVRVirtualDisplay_Version ) == 0 )
			return &telaVirtual;
		return nullptr;
	}

	void DebugRequest( const char *, char *resp, uint32_t tam ) override
	{
		if ( tam >= 1 )
			resp[ 0 ] = 0;
	}

	DriverPose_t GetPose() override
	{
		DriverPose_t p{};
		p.qWorldFromDriverRotation.w = 1;
		p.qDriverFromHeadRotation.w = 1;
		p.qRotation = rotacaoCabeca();
		p.vecPosition[ 0 ] = 0;
		p.vecPosition[ 1 ] = alturaOlhos;
		p.vecPosition[ 2 ] = 0;
		p.shouldApplyHeadModel = true;
		p.willDriftInYaw = true;
		p.poseIsValid = true;
		p.deviceIsConnected = true;
		p.result = TrackingResult_Running_OK;
		return p;
	}
};

// ---------------------------------------------------------------------------
// Mão virtual direita: aponta para onde a cabeça olha. Serve de ponteiro nos
// menus do jogo; o gatilho dela é o botão A do controle do Xbox.
// Finge ser um controle do Vive para o jogo usar os comandos padrão dele.
// ---------------------------------------------------------------------------
// analógico do XInput com zona morta circular, saída de -1 a 1
static void analogicoGiro( int16_t ix, int16_t iy, float &x, float &y )
{
	float fx = ix / 32767.0f, fy = iy / 32767.0f;
	float m = std::sqrt( fx * fx + fy * fy );
	const float zona = 0.24f;
	if ( m < zona ) { x = 0; y = 0; return; }
	float k = ( ( m - zona ) / ( 1.0f - zona ) ) / m;
	x = fx * k; y = fy * k;
	if ( x > 1 ) x = 1;
	if ( x < -1 ) x = -1;
	if ( y > 1 ) y = 1;
	if ( y < -1 ) y = -1;
}

class MaoGiro : public ITrackedDeviceServerDriver
{
public:
	// desvio da mira feito pelo analógico esquerdo enquanto o ponteiro está ligado (graus)
	std::atomic< double > desvioYaw{ 0.0 }, desvioPitch{ 0.0 };
	uint32_t indice = k_unTrackedDeviceIndexInvalid;
	std::atomic< bool > ativo{ false };
	std::thread threadMao;
	float alturaOlhos = 0.0f;
	float inclinacao = 0.0f;   // graus extras para cima (+) ou para baixo (-)
	bool sempre = false;       // true = mão sempre ligada (ignora o botão)
	VRInputComponentHandle_t hGatilhoClick = k_ulInvalidInputComponentHandle;
	VRInputComponentHandle_t hGatilhoValor = k_ulInvalidInputComponentHandle;
	VRInputComponentHandle_t hOutros[ 8 ] = {};
	VRInputComponentHandle_t hHaptico = k_ulInvalidInputComponentHandle;

	EVRInitError Activate( uint32_t unObjectId ) override
	{
		indice = unObjectId;
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer( indice );
		VRProperties()->SetStringProperty( c, Prop_ModelNumber_String, "Vive. Controller MV" );
		VRProperties()->SetStringProperty( c, Prop_ManufacturerName_String, "HTC" );
		VRProperties()->SetStringProperty( c, Prop_TrackingSystemName_String, "girovr" );
		VRProperties()->SetStringProperty( c, Prop_RenderModelName_String, "vr_controller_vive_1_5" );
		VRProperties()->SetStringProperty( c, Prop_ControllerType_String, "vive_controller" );
		VRProperties()->SetStringProperty( c, Prop_InputProfilePath_String, "{htc}/input/vive_controller_profile.json" );
		VRProperties()->SetInt32Property( c, Prop_ControllerRoleHint_Int32, TrackedControllerRole_RightHand );
		VRProperties()->SetBoolProperty( c, Prop_WillDriftInYaw_Bool, true );

		IVRDriverInput *in = VRDriverInput();
		in->CreateBooleanComponent( c, "/input/trigger/click", &hGatilhoClick );
		in->CreateScalarComponent( c, "/input/trigger/value", &hGatilhoValor, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided );
		in->CreateBooleanComponent( c, "/input/system/click", &hOutros[ 0 ] );
		in->CreateBooleanComponent( c, "/input/application_menu/click", &hOutros[ 1 ] );
		in->CreateBooleanComponent( c, "/input/grip/click", &hOutros[ 2 ] );
		in->CreateBooleanComponent( c, "/input/trackpad/click", &hOutros[ 3 ] );
		in->CreateBooleanComponent( c, "/input/trackpad/touch", &hOutros[ 4 ] );
		in->CreateScalarComponent( c, "/input/trackpad/x", &hOutros[ 5 ], VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided );
		in->CreateScalarComponent( c, "/input/trackpad/y", &hOutros[ 6 ], VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided );
		in->CreateHapticComponent( c, "/output/haptic", &hHaptico );

		ativo = true;
		threadMao = std::thread( [ this ]() {
			bool ultimoA = false, ultimoLigado = false, primeiro = true, apontavaAntes = false;
			while ( ativo )
			{
				uint32_t f = g_maoFlags.load();
				if ( g_modoCentro.load() )
					f = ( f & 1 ) | 2; // ponteiro sempre ligado; só o A importa
				bool apontando = ( f & 2 ) != 0;
				if ( apontando && !apontavaAntes ) { desvioYaw = 0.0; desvioPitch = 0.0; } // começa no centro do olhar
				apontavaAntes = apontando;
				if ( apontando && !g_modoCentro.load() )
				{
					// analógico esquerdo move a mira (70 graus por segundo no máximo)
					int16_t lx, ly;
					{
						std::lock_guard< std::mutex > l( g_pad.m );
						lx = g_pad.lx; ly = g_pad.ly;
					}
					float x, y;
					analogicoGiro( lx, ly, x, y );
					const double dt = 0.008, vel = 70.0;
					double ny = desvioYaw + x * vel * dt, np = desvioPitch + y * vel * dt;
					if ( ny > 60 ) ny = 60;
					if ( ny < -60 ) ny = -60;
					if ( np > 45 ) np = 45;
					if ( np < -45 ) np = -45;
					desvioYaw = ny; desvioPitch = np;
				}
				bool ligado = sempre || g_modoCentro.load() || ( f & 2 ) != 0;
				bool a = ( f & 2 ) != 0 && ( f & 1 ) != 0; // A só clica com o ponteiro ligado
				if ( a != ultimoA || primeiro )
				{
					VRDriverInput()->UpdateBooleanComponent( hGatilhoClick, a, 0 );
					VRDriverInput()->UpdateScalarComponent( hGatilhoValor, a ? 1.0f : 0.0f, 0 );
					ultimoA = a;
				}
				if ( ligado != ultimoLigado || primeiro )
				{
					registrar( ligado ? "[girovr] mao virtual ligada" : "[girovr] mao virtual desligada" );
					ultimoLigado = ligado;
				}
				primeiro = false;
				VRServerDriverHost()->TrackedDevicePoseUpdated( indice, poseMao( ligado, ( f & 2 ) != 0 ), sizeof( DriverPose_t ) );
				std::this_thread::sleep_for( std::chrono::milliseconds( 8 ) );
			}
		} );
		registrar( "[girovr] mao virtual ativada" );
		return VRInitError_None;
	}

	void Deactivate() override
	{
		if ( ativo.exchange( false ) && threadMao.joinable() )
			threadMao.join();
		indice = k_unTrackedDeviceIndexInvalid;
	}

	void EnterStandby() override {}
	void *GetComponent( const char * ) override { return nullptr; }
	void DebugRequest( const char *, char *resp, uint32_t tam ) override
	{
		if ( tam >= 1 )
			resp[ 0 ] = 0;
	}

	DriverPose_t poseMao( bool ligado, bool apontando = true )
	{
		if ( g_modoCentro.load() )
		{
			// mão 10 cm atrás do centro da cabeça, apontando para onde você olha:
			// o raio passa pelo meio dos olhos e cai no centro da visão (fica fora da vista)
			const double atras[ 3 ] = { 0.0, 0.0, 0.10 };
			HmdQuaternion_t qCab = rotacaoCabeca();
			DriverPose_t p{};
			p.qWorldFromDriverRotation.w = 1;
			p.qDriverFromHeadRotation.w = 1;
			p.qRotation = mult( qCab, eixoAngulo( 1, 0, 0, inclinacao ) );
			double o[ 3 ];
			girar( qCab, atras, o );
			p.vecPosition[ 0 ] = o[ 0 ];
			p.vecPosition[ 1 ] = alturaOlhos + o[ 1 ];
			p.vecPosition[ 2 ] = o[ 2 ];
			p.shouldApplyHeadModel = true; // igual ao óculos, para o raio sair do mesmo ponto dos olhos
			p.willDriftInYaw = true;
			p.poseIsValid = true;
			p.deviceIsConnected = true;
			p.result = TrackingResult_Running_OK;
			return p;
		}
		if ( ligado && !apontando )
		{
			// ponteiro desligado: mão parada, abaixada ao lado do corpo (não atrapalha o jogo)
			DriverPose_t p{};
			p.qWorldFromDriverRotation.w = 1;
			p.qDriverFromHeadRotation.w = 1;
			p.qRotation.w = 1;
			p.vecPosition[ 0 ] = 0.25;
			p.vecPosition[ 1 ] = alturaOlhos - 0.65;
			p.vecPosition[ 2 ] = -0.10;
			p.poseIsValid = true;
			p.deviceIsConnected = true;
			p.result = TrackingResult_Running_OK;
			return p;
		}
		const double kAlvo = 1.5;                         // distância do ponto que o olhar mira (m)
		const double off[ 3 ] = { 0.0, -0.10, -0.15 };    // mão: 10 cm abaixo e 15 cm à frente dos olhos
		HmdQuaternion_t qCab = rotacaoCabeca();
		// inclina a mão um pouco para cima para o raio cruzar o olhar a ~1,5 m
		double ajuste = std::atan2( -off[ 1 ], kAlvo + off[ 2 ] ) * 180.0 / 3.14159265358979323846 + inclinacao;
		DriverPose_t p{};
		p.qWorldFromDriverRotation.w = 1;
		p.qDriverFromHeadRotation.w = 1;
		p.qRotation = mult( mult( qCab, eixoAngulo( 0, 1, 0, -desvioYaw.load() ) ), eixoAngulo( 1, 0, 0, ajuste + desvioPitch.load() ) );
		double o[ 3 ];
		girar( qCab, off, o );
		p.vecPosition[ 0 ] = o[ 0 ];
		p.vecPosition[ 1 ] = alturaOlhos + o[ 1 ];
		p.vecPosition[ 2 ] = o[ 2 ];
		p.shouldApplyHeadModel = false;
		p.willDriftInYaw = true;
		p.poseIsValid = ligado;
		p.deviceIsConnected = ligado;
		p.result = ligado ? TrackingResult_Running_OK : TrackingResult_Uninitialized;
		return p;
	}

	DriverPose_t GetPose() override { return poseMao( sempre || g_modoCentro.load() || ( g_maoFlags.load() & 2 ) != 0, g_modoCentro.load() || ( g_maoFlags.load() & 2 ) != 0 ); }
};

// ---------------------------------------------------------------------------
// Controle virtual: o controle do Xbox visto pelo SteamVR como "gamepad", mas
// com posição — ele fica à frente da cabeça e aponta para onde você olha.
// Com a opção "Cursor do controle nos menus de RV" do jogo, o cursor dos
// menus segue a cabeça. Substitui o complemento "gamepad" do SteamVR.
// ---------------------------------------------------------------------------
class ControleGiro : public ITrackedDeviceServerDriver
{
public:
	uint32_t indice = k_unTrackedDeviceIndexInvalid;
	std::atomic< bool > ativo{ false };
	std::thread threadPad;
	float alturaOlhos = 0.0f;
	float inclinacao = 0.0f;
	struct Botao { uint16_t mascara; const char *caminho; VRInputComponentHandle_t h; };
	Botao botoes[ 16 ] = {
		{ 0x1000, "/input/a/click", 0 }, { 0x2000, "/input/b/click", 0 },
		{ 0x4000, "/input/x/click", 0 }, { 0x8000, "/input/y/click", 0 },
		{ 0x0020, "/input/back/click", 0 }, { 0x0010, "/input/start/click", 0 },
		{ 0x0001, "/input/dpad_up/click", 0 }, { 0x0002, "/input/dpad_down/click", 0 },
		{ 0x0004, "/input/dpad_left/click", 0 }, { 0x0008, "/input/dpad_right/click", 0 },
		{ 0x0100, "/input/shoulder_left/click", 0 }, { 0x0200, "/input/shoulder_right/click", 0 },
		{ 0x0040, "/input/joystick_left/click", 0 }, { 0x0080, "/input/joystick_right/click", 0 },
		{ 0x0400, "/input/guide/click", 0 }, { 0x0000, nullptr, 0 } };
	VRInputComponentHandle_t hLT = 0, hRT = 0, hLX = 0, hLY = 0, hRX = 0, hRY = 0;

	EVRInitError Activate( uint32_t unObjectId ) override
	{
		indice = unObjectId;
		PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer( indice );
		VRProperties()->SetStringProperty( c, Prop_ModelNumber_String, "Giro VR Gamepad" );
		VRProperties()->SetStringProperty( c, Prop_ManufacturerName_String, "Giro VR" );
		VRProperties()->SetStringProperty( c, Prop_TrackingSystemName_String, "girovr" );
		VRProperties()->SetStringProperty( c, Prop_ControllerType_String, "gamepad" );
		VRProperties()->SetStringProperty( c, Prop_InputProfilePath_String, "{gamepad}/input/gamepad_profile.json" );
		VRProperties()->SetInt32Property( c, Prop_ControllerRoleHint_Int32, TrackedControllerRole_OptOut );
		VRProperties()->SetBoolProperty( c, Prop_WillDriftInYaw_Bool, true );

		IVRDriverInput *in = VRDriverInput();
		for ( auto &b : botoes )
			if ( b.caminho ) in->CreateBooleanComponent( c, b.caminho, &b.h );
		in->CreateScalarComponent( c, "/input/trigger_left/value", &hLT, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided );
		in->CreateScalarComponent( c, "/input/trigger_right/value", &hRT, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided );
		in->CreateScalarComponent( c, "/input/joystick_left/x", &hLX, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided );
		in->CreateScalarComponent( c, "/input/joystick_left/y", &hLY, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided );
		in->CreateScalarComponent( c, "/input/joystick_right/x", &hRX, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided );
		in->CreateScalarComponent( c, "/input/joystick_right/y", &hRY, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided );

		ativo = true;
		threadPad = std::thread( [ this ]() {
			while ( ativo )
			{
				uint16_t bt; uint8_t lt, rt; int16_t lx, ly, rx, ry;
				{
					std::lock_guard< std::mutex > l( g_pad.m );
					bt = g_pad.botoes; lt = g_pad.lt; rt = g_pad.rt;
					lx = g_pad.lx; ly = g_pad.ly; rx = g_pad.rx; ry = g_pad.ry;
				}
				if ( g_maoFlags.load() & 2 ) // menu aberto (View): o jogo só "sente" a mão
				{
					// ponteiro ligado: o jogo precisa "sentir" só a mão nos menus. O A vira clique da mão,
					// o analógico esquerdo move a mira dela; o controle só passa B, View e Menu.
					bt &= ( 0x2000 | 0x0020 | 0x0010 );
					lt = rt = 0;
					lx = ly = rx = ry = 0;
				}
				IVRDriverInput *in = VRDriverInput();
				for ( auto &b : botoes )
					if ( b.caminho ) in->UpdateBooleanComponent( b.h, ( bt & b.mascara ) != 0, 0 );
				in->UpdateScalarComponent( hLT, lt / 255.0f, 0 );
				in->UpdateScalarComponent( hRT, rt / 255.0f, 0 );
				float x, y;
				analogico( lx, ly, x, y );
				in->UpdateScalarComponent( hLX, x, 0 );
				in->UpdateScalarComponent( hLY, y, 0 );
				analogico( rx, ry, x, y );
				in->UpdateScalarComponent( hRX, x, 0 );
				in->UpdateScalarComponent( hRY, y, 0 );
				VRServerDriverHost()->TrackedDevicePoseUpdated( indice, GetPose(), sizeof( DriverPose_t ) );
				std::this_thread::sleep_for( std::chrono::milliseconds( 8 ) );
			}
		} );
		registrar( "[girovr] controle virtual ativado" );
		return VRInitError_None;
	}

	// zona morta circular como a do XInput, saída de -1 a 1
	static void analogico( int16_t ix, int16_t iy, float &x, float &y )
	{
		float fx = ix / 32767.0f, fy = iy / 32767.0f;
		float m = std::sqrt( fx * fx + fy * fy );
		const float zona = 0.24f;
		if ( m < zona ) { x = 0; y = 0; return; }
		float k = ( ( m - zona ) / ( 1.0f - zona ) ) / m;
		x = fx * k; y = fy * k;
		if ( x > 1 ) x = 1; if ( x < -1 ) x = -1;
		if ( y > 1 ) y = 1; if ( y < -1 ) y = -1;
	}

	void Deactivate() override
	{
		if ( ativo.exchange( false ) && threadPad.joinable() )
			threadPad.join();
		indice = k_unTrackedDeviceIndexInvalid;
	}
	void EnterStandby() override {}
	void *GetComponent( const char * ) override { return nullptr; }
	void DebugRequest( const char *, char *resp, uint32_t tam ) override
	{
		if ( tam >= 1 )
			resp[ 0 ] = 0;
	}

	DriverPose_t GetPose() override
	{
		const double off[ 3 ] = { 0.0, -0.10, -0.25 };
		HmdQuaternion_t qCab = rotacaoCabeca();
		double ajuste = std::atan2( -off[ 1 ], 1.5 + off[ 2 ] ) * 180.0 / 3.14159265358979323846 + inclinacao;
		DriverPose_t p{};
		p.qWorldFromDriverRotation.w = 1;
		p.qDriverFromHeadRotation.w = 1;
		p.qRotation = mult( qCab, eixoAngulo( 1, 0, 0, ajuste ) );
		double o[ 3 ];
		girar( qCab, off, o );
		p.vecPosition[ 0 ] = o[ 0 ];
		p.vecPosition[ 1 ] = alturaOlhos + o[ 1 ];
		p.vecPosition[ 2 ] = o[ 2 ];
		p.shouldApplyHeadModel = false;
		p.willDriftInYaw = true;
		p.poseIsValid = true;
		p.deviceIsConnected = true;
		p.result = TrackingResult_Running_OK;
		return p;
	}
};

// ---------------------------------------------------------------------------
// Provedor: registra o óculos e escuta o UDP
// ---------------------------------------------------------------------------
class ProvedorGiro : public IServerTrackedDeviceProvider
{
public:
	OculosGiro *oculos = nullptr;
	MaoGiro *mao = nullptr;
	ControleGiro *pad = nullptr;
	std::atomic< bool > rodando{ false };
	std::thread threadUdp;
	SOCKET sock = INVALID_SOCKET;

	EVRInitError Init( IVRDriverContext *pDriverContext ) override
	{
		VR_INIT_SERVER_DRIVER_CONTEXT( pDriverContext );
		registrar( "[girovr] iniciando driver" );

		int porta = VRSettings()->GetInt32( kSecao, "porta_udp" );
		if ( porta <= 0 ) porta = 4243;
		iniciarUdp( porta );

		oculos = new OculosGiro();
		if ( !VRServerDriverHost()->TrackedDeviceAdded( "GIROVR-0001", TrackedDeviceClass_HMD, oculos ) )
		{
			registrar( "[girovr] falha ao adicionar o oculos" );
			return VRInitError_Driver_Unknown;
		}

		EVRSettingsError err = VRSettingsError_None;
		bool usarPad = VRSettings()->GetBool( kSecao, "controle_virtual", &err );
		if ( err != VRSettingsError_None ) usarPad = true;
		if ( usarPad )
		{
			pad = new ControleGiro();
			pad->alturaOlhos = oculos->alturaOlhos;
			err = VRSettingsError_None;
			float inc = VRSettings()->GetFloat( kSecao, "controle_inclinacao", &err );
			if ( err == VRSettingsError_None ) pad->inclinacao = inc;
			if ( !VRServerDriverHost()->TrackedDeviceAdded( "GIROVR-PAD", TrackedDeviceClass_Controller, pad ) )
				registrar( "[girovr] falha ao adicionar o controle virtual" );
		}

		err = VRSettingsError_None;
		bool centro = VRSettings()->GetBool( kSecao, "mao_centro", &err );
		g_modoCentro = ( err == VRSettingsError_None ) && centro;
		err = VRSettingsError_None;
		bool ponto = VRSettings()->GetBool( kSecao, "ponto_centro", &err );
		g_pontoCentro = ( err == VRSettingsError_None ) && ponto;
		if ( g_modoCentro ) registrar( "[girovr] modo ponto no centro" );

		err = VRSettingsError_None;
		bool usarMao = VRSettings()->GetBool( kSecao, "mao_virtual", &err );
		if ( err != VRSettingsError_None ) usarMao = false;
		if ( usarMao )
		{
			mao = new MaoGiro();
			mao->alturaOlhos = oculos->alturaOlhos;
			err = VRSettingsError_None;
			float inc = VRSettings()->GetFloat( kSecao, "mao_inclinacao", &err );
			if ( err == VRSettingsError_None ) mao->inclinacao = inc;
			err = VRSettingsError_None;
			bool sempre = VRSettings()->GetBool( kSecao, "mao_sempre", &err );
			if ( err == VRSettingsError_None ) mao->sempre = sempre;
			if ( !VRServerDriverHost()->TrackedDeviceAdded( "GIROVR-MAO-D", TrackedDeviceClass_Controller, mao ) )
				registrar( "[girovr] falha ao adicionar a mao virtual" );
		}
		return VRInitError_None;
	}

	void iniciarUdp( int porta )
	{
		WSADATA w;
		if ( WSAStartup( MAKEWORD( 2, 2 ), &w ) != 0 )
			return;
		sock = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
		if ( sock == INVALID_SOCKET )
			return;
		sockaddr_in end{};
		end.sin_family = AF_INET;
		end.sin_port = htons( (u_short)porta );
		end.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
		if ( bind( sock, (sockaddr *)&end, sizeof( end ) ) != 0 )
		{
			registrar( "[girovr] porta UDP ocupada" );
			closesocket( sock );
			sock = INVALID_SOCKET;
			return;
		}
		DWORD timeout = 300;
		setsockopt( sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof( timeout ) );
		rodando = true;
		threadUdp = std::thread( [ this ]() {
			double d[ 8 ];
			while ( rodando )
			{
				int n = recv( sock, (char *)d, sizeof( d ), 0 );
				if ( n == 16 && std::memcmp( d, "GPAD", 4 ) == 0 )
				{
					const char *q = (const char *)d + 4;
					std::lock_guard< std::mutex > l( g_pad.m );
					std::memcpy( &g_pad.botoes, q, 2 );
					g_pad.lt = (uint8_t)q[ 2 ];
					g_pad.rt = (uint8_t)q[ 3 ];
					std::memcpy( &g_pad.lx, q + 4, 2 );
					std::memcpy( &g_pad.ly, q + 6, 2 );
					std::memcpy( &g_pad.rx, q + 8, 2 );
					std::memcpy( &g_pad.ry, q + 10, 2 );
					g_pad.ultimo = agoraMs();
				}
				else if ( n == 8 && std::memcmp( d, "GMAO", 4 ) == 0 )
				{
					uint32_t f;
					std::memcpy( &f, (const char *)d + 4, 4 );
					g_maoFlags = f;
				}
				else if ( n == 48 )
				{
					std::lock_guard< std::mutex > l( g_ori.m );
					g_ori.yaw = d[ 3 ];
					g_ori.pitch = d[ 4 ];
					g_ori.roll = d[ 5 ];
					g_ori.ultimaLeitura = agoraMs();
				}
			}
		} );
		registrar( "[girovr] escutando UDP" );
	}

	void Cleanup() override
	{
		rodando = false;
		if ( sock != INVALID_SOCKET )
		{
			closesocket( sock );
			sock = INVALID_SOCKET;
		}
		if ( threadUdp.joinable() )
			threadUdp.join();
		WSACleanup();
		VR_CLEANUP_SERVER_DRIVER_CONTEXT();
	}

	const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }

	void RunFrame() override
	{
		VREvent_t e;
		while ( VRServerDriverHost()->PollNextEvent( &e, sizeof( e ) ) )
		{
		}
	}

	// o celular não tem sensor de presença: nunca deixar o SteamVR entrar em espera
	bool ShouldBlockStandbyMode() override { return true; }
	void EnterStandby() override {}
	void LeaveStandby() override {}
};

static ProvedorGiro g_provedor;

extern "C" __declspec( dllexport ) void *HmdDriverFactory( const char *pInterfaceName, int *pReturnCode )
{
	if ( std::strcmp( IServerTrackedDeviceProvider_Version, pInterfaceName ) == 0 )
		return &g_provedor;
	if ( pReturnCode )
		*pReturnCode = VRInitError_Init_InterfaceNotFound;
	return nullptr;
}
