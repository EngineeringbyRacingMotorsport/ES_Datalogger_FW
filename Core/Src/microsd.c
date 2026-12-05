#include "microsd.h"
#include "ff.h"
#include <stdio.h>
#include <string.h>

/* ---- Parametres ----------------------------------------------------- */
#define SYNC_PERIOD_MS    1000U   // Cada quant es força l'escriptura física a la SD (f_sync)
#define RETRY_PERIOD_MS   2000U   // Cada quant es reintenta muntar la SD després d'un error

/* ---- Llista única de senyals: capçalera i dades surten d'aquí --------
 * Per afegir una senyal: afegeix X(nom) on vulguis. Tot es guarda com a enter amb signe. */
#define LOG_FIELDS(X) \
    /* FrontECU */ \
    X(FpDIGRpot) X(FpDIGLpot) X(FpANLRspeed) X(FpANLLspeed) X(FpANLbrake) \
    X(FpINTtsoff) X(FpINTsbms) X(FpINTr2d) X(FpINTmenu) X(FpDIGmicrosd) X(FpDIGphase) \
    X(FpSDCinertia) X(FpSDCbots) X(FpSDCcsdb) X(FpERRapps) X(FpDIGrefri) X(FpDIGr2d) \
    X(FpINTrefrion) X(FpDIGvel) X(FpSHU) X(FpANLRpot) X(FpANLlv) \
    /* RearECU */ \
    X(RpSIGlvs) X(RpSHU) X(RpSDChvd) X(RpSDCtsms) X(RpSDClsdb) X(RpSDCrsdb) \
    X(RpSTAbrkledR) X(RpSTAbrkledG) X(RpSTAbrkledB) \
    /* Inversor / Motor */ \
    X(IpANLmaxt) X(MpANLmaxt) X(IpRPM) X(IpI) X(IpV) X(IpPar) X(IpT_IGBT) X(IpT_Mot) \
    X(IpErrL1) X(IpErrH1) X(IpErrL2) X(IpErrH2) \
    X(RpANLtempoutinv) X(RpANLtempininv) X(RpANLtempinmot) X(RpANLtempoutmot) \
    X(RpANLRRsus) X(RpANLRLsus) \
    /* BMS */ \
    X(BpANLbatc) X(BpANLmaxt) X(BpANLbatv) X(BpANLmaxtid) X(BpANLmint) X(BpANLmintid) X(BpANLlv) \
    /* HVAB */ \
    X(ApTHRhv) X(ApSHU) \
    /* HVDB */ \
    X(BpTHRbrake) X(BpTHRcurrent) X(BpERRplaus) X(DpINTtsalred) X(BpSDC) X(DpSDC) \
    X(DpTHRhv) X(DpLCHdischarge) X(DpSDCintlck1) X(DpSDCintlck2) X(BpSHU) X(DpSHU) \
    /* TSALGreen */ \
    X(TpDIGspre) X(TpDIGsairp) X(TpDIGsairn) X(TpDIGipre) X(TpDIGiairp) X(TpDIGiairn) \
    X(TpTHRhv) X(TpERRscs) X(TpTHRdis) X(TpLCH) X(TpINTled) \
    /* SDCReset */ \
    X(SpERRbms) X(SpERRimd) X(SpLCHebms) X(SpLCHeimd) X(SpINTresbut) X(SpSDCbms) \
    X(SpSDCimd) X(SpSHU) \
    /* GCSB */ \
    X(GpSTAShtOut)

#define HDR(f)  "," #f
#define FMT(f)  ",%d"
#define ARG(f)  , (int)snap.f

// La capçalera és una cadena constant a Flash (no ocupa RAM)
static const char csv_header[] = "Timestamp_ms" LOG_FIELDS(HDR) "\n";

// Variables de treball de FatFS
FATFS FatFs;                  // Handle del sistema de fitxers
FIL myFile;                   // Handle del fitxer actiu (queda OBERT mentre la SD funciona)
volatile FRESULT fresult;     // Estat de les operacions de FatFS
UINT bytesWritten;            // Bytes escrits realment
extern SPI_HandleTypeDef hspi1;

// Estat
static uint8_t  sd_is_initialized = 0;   // 1 = SD muntada i fitxer obert
static uint8_t  tried_once        = 0;
static uint32_t last_sync_tick    = 0;
static uint32_t last_try_tick     = 0;
static char     current_filename[32] = {0};
static char     row_buffer[900];

/**
 * @brief Tanca i desmunta després d'un error, per poder reintentar-ho més tard.
 */
static void MicroSD_Fail(void) {
    if (sd_is_initialized) f_close(&myFile);
    f_mount(NULL, "", 0);
    sd_is_initialized = 0;
}

/**
 * @brief Cerca el primer nom lliure /LOG_0001.csv, /LOG_0002.csv...
 * @return 0 si l'ha trobat, -1 si hi ha un error real de la SD.
 */
static int Find_Next_Filename(void) {
    FILINFO fno;

    for (unsigned file_index = 1; file_index < 10000; file_index++) {
        snprintf(current_filename, sizeof(current_filename), "/LOG_%04u.csv", file_index);

        fresult = f_stat(current_filename, &fno);

        if (fresult == FR_NO_FILE) return 0;   // Lliure
        if (fresult != FR_OK) return -1;       // Error de SD: no seguir buscant
    }
    return -1;
}

/**
 * @brief Munta la SD, crea un fitxer nou, escriu la capçalera i el deixa OBERT.
 * @return 0 en cas d'èxit, -1 si hi ha error.
 */
int MicroSD_Init(void) {
    last_try_tick = HAL_GetTick();
    tried_once = 1;
    sd_is_initialized = 0;

    // f_mount(...,1) ja crida disk_initialize (que gestiona CS i els polsos de rellotge)
    fresult = f_mount(&FatFs, "", 1);
    if (fresult != FR_OK) {
        f_mount(NULL, "", 0);
        return -1;
    }

    if (Find_Next_Filename() != 0) {
        f_mount(NULL, "", 0);
        return -1;
    }

    // FA_CREATE_NEW: mai trepitja un fitxer existent
    fresult = f_open(&myFile, current_filename, FA_CREATE_NEW | FA_WRITE);
    if (fresult != FR_OK) {
        f_mount(NULL, "", 0);
        return -1;
    }
    sd_is_initialized = 1;

    fresult = f_write(&myFile, csv_header, sizeof(csv_header) - 1, &bytesWritten);
    if (fresult != FR_OK || bytesWritten != sizeof(csv_header) - 1 ||
        (fresult = f_sync(&myFile)) != FR_OK) {
        MicroSD_Fail();
        return -1;
    }

    last_sync_tick = HAL_GetTick();
    return 0;
}

/**
 * @brief Afegeix una fila al CSV amb l'estat actual de DICCP.
 * @return 0 si s'ha escrit correctament, -1 si hi ha error.
 */
int MicroSD_LogData(volatile DICCP_t *DICCP) {
    uint32_t now = HAL_GetTick();

    // Si no hi ha fitxer obert, reintentar cada RETRY_PERIOD_MS
    if (!sd_is_initialized) {
        if (tried_once && (now - last_try_tick) < RETRY_PERIOD_MS) return -1;
        if (MicroSD_Init() != 0) return -1;
    }

    // Còpia coherent de l'estructura (la CAN la modifica per interrupció)
    DICCP_t snap;
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    memcpy(&snap, (const void *)DICCP, sizeof(snap));
    __set_PRIMASK(primask);

    int len = snprintf(row_buffer, sizeof(row_buffer), "%lu" LOG_FIELDS(FMT) "\n",
                       (unsigned long)now LOG_FIELDS(ARG));

    if (len <= 0 || len >= (int)sizeof(row_buffer)) return -1;   // Buffer massa petit

    fresult = f_write(&myFile, row_buffer, (UINT)len, &bytesWritten);
    if (fresult != FR_OK || bytesWritten != (UINT)len) {
        MicroSD_Fail();
        return -1;
    }

    // Escriptura física periòdica: si es talla l'alimentació es perd com a molt ~1 s
    if ((now - last_sync_tick) >= SYNC_PERIOD_MS) {
        last_sync_tick = now;
        fresult = f_sync(&myFile);
        if (fresult != FR_OK) {
            MicroSD_Fail();
            return -1;
        }
    }

    return 0;
}

/**
 * @brief Tanca el fitxer i desmunta el sistema de fitxers de forma segura.
 */
void MicroSD_Unmount(void) {
    if (sd_is_initialized) {
        f_sync(&myFile);
        f_close(&myFile);
    }
    f_mount(NULL, "", 0);
    sd_is_initialized = 0;
}
