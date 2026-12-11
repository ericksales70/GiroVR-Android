// Giro VR - driver SteamVR
// Cria um óculos (HMD) virtual cuja orientação vem do giroscópio do celular,
// recebida por UDP do servidor do Giro VR (6 doubles: x, y, z, yaw, pitch, roll em graus).
// A imagem do óculos é desenhada pelo SteamVR numa janela do desktop (lado a lado,
// um olho em cada metade); o servidor do Giro VR captura essa janela e manda ao celular.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <openvr_driver.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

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
// Tela do óculos: janela no desktop, dois olhos lado a lado, sem distorção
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
	bool IsDisplayOnDesktop() override { return true; }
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
// O óculos
// ---------------------------------------------------------------------------
class OculosGiro : public ITrackedDeviceServerDriver
{
public:
	TelaGiro tela;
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
		VRProperties()->SetBoolProperty( c, Prop_DisplayDebugMode_Bool, true );
		VRProperties()->SetBoolProperty( c, Prop_HasDisplayComponent_Bool, true );
		VRProperties()->SetBoolProperty( c, Prop_HasCameraComponent_Bool, false );
		VRProperties()->SetBoolProperty( c, Prop_HasDriverDirectModeComponent_Bool, false );
		VRProperties()->SetBoolProperty( c, Prop_HasVirtualDisplayComponent_Bool, false );
		VRProperties()->SetBoolProperty( c, Prop_ContainsProximitySensor_Bool, false );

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
		indice = k_unTrackedDeviceIndexInvalid;
	}

	void EnterStandby() override {}

	void *GetComponent( const char *nome ) override
	{
		if ( std::strcmp( nome, IVRDisplayComponent_Version ) == 0 )
			return &tela;
		return nullptr;
	}

	void DebugRequest( const char *, char *resp, uint32_t tam ) override
	{
		if ( tam >= 1 )
			resp[ 0 ] = 0;
	}

	DriverPose_t GetPose() override
	{
		double yaw, pitch, roll;
		{
			std::lock_guard< std::mutex > l( g_ori.m );
			yaw = g_ori.yaw;
			pitch = g_ori.pitch;
			roll = g_ori.roll;
		}
		DriverPose_t p{};
		p.qWorldFromDriverRotation.w = 1;
		p.qDriverFromHeadRotation.w = 1;
		// SteamVR: Y para cima, -Z para frente.
		// virar à direita = giro negativo em Y; olhar para cima = giro positivo em X;
		// inclinar para a direita = giro negativo em Z.
		p.qRotation = mult( mult( eixoAngulo( 0, 1, 0, -yaw ), eixoAngulo( 1, 0, 0, pitch ) ), eixoAngulo( 0, 0, 1, -roll ) );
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
// Provedor: registra o óculos e escuta o UDP
// ---------------------------------------------------------------------------
class ProvedorGiro : public IServerTrackedDeviceProvider
{
public:
	OculosGiro *oculos = nullptr;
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
			double d[ 6 ];
			while ( rodando )
			{
				int n = recv( sock, (char *)d, sizeof( d ), 0 );
				if ( n == (int)sizeof( d ) )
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
