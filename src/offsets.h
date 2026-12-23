#pragma once
#include <cstdint>

// ============================================================
//  Strinova (UE4.25.4) offsets — Dumper-7 SDK 実値
//  出典: SDK-Strinova-Win64-Shipping.zip (UC, 2025/11/27)
//  ※ exeが2025/12/16ビルドのため絶対オフセットは要ランタイム検証
// ============================================================
namespace Off {

    // ---- モジュールベースからの絶対オフセット (find_offsets 実行時特定 2025/12/23) ----
    inline uint64_t GObjects     = 0x07384DC0;  // confirmed: FUObjectArray構造検証済み
    inline uint64_t GNames       = 0x0736B880;  // confirmed: FNamePool (None+ByteProperty 検証済み)
    inline uint64_t GWorld       = 0x06FDB6D8;  // confirmed: GEngine解決UWorld一致 + verify OK
    inline uint64_t GEngine      = 0x06FD75C8;  // confirmed
    inline uint64_t AppendString = 0x027F1E00;
    inline uint64_t ProcessEvent = 0x029E12C0;

    // ---- UWorld ----
    constexpr uint64_t W_PersistentLevel = 0x30;
    constexpr uint64_t W_GameState       = 0x130;
    constexpr uint64_t W_GameInstance    = 0x188;

    // ---- AGameStateBase ----
    constexpr uint64_t GS_PlayerArray    = 0x328; // TArray<APlayerState*>

    // ---- APlayerState ----
    constexpr uint64_t PS_PawnPrivate    = 0x370; // APawn*
    constexpr uint64_t PS_TeamID         = 0x238; // uint8 チームID (実行時確認: 5v5で4/5分割)
    // ---- ACyPlayerStateBase ----
    constexpr uint64_t CPS_CampID        = 0x448; // int32 陣営ID (未検証)

    // ---- UGameInstance / ULocalPlayer / APlayerController ----
    constexpr uint64_t GI_LocalPlayers   = 0x38;
    constexpr uint64_t LP_Controller     = 0x30;
    constexpr uint64_t PC_AckPawn        = 0x390;
    constexpr uint64_t PC_CameraManager  = 0x3A8;

    // ---- APlayerCameraManager ----
    // 実行時特定: 3箇所に同じPOVが存在 (0x1020/0x1CD0/0x2300)。1CD0 = CameraCachePrivate側
    constexpr uint64_t CM_POV            = 0x1CD0;
    //   POV内: +0x00 Location(FVector) / +0x0C Rotation(FRotator) / +0x18 FOV(float)

    // ---- AActor ----
    constexpr uint64_t A_RootComponent   = 0x168;
    constexpr uint64_t A_LastRenderTime  = 0x14C; // 視認判定代替案
    constexpr uint64_t APawn_PlayerState = 0x330;

    // ---- USceneComponent ----
    constexpr uint64_t SC_RelativeLocation = 0x198; // root compなら≒ワールド座標
    // ComponentToWorld は private でSDK未収録 → 0x1DA-0x268のパッド領域内。
    // 16byte整列で有効候補: 0x1E0/0x1F0/0x200/0x210/0x220/0x230/0x240/0x250
    // 検証法: FTransform読んで Scale3D≈(1,1,1) かつ quatノルム≈1
    // ComponentToWorld: 改造UE4で標準位置に無し → 未使用 (head=pos+Z固定オフセット)
    inline uint64_t SC_ComponentToWorld = 0x0;
    constexpr float   HEAD_Z   = 165.f;  // 頭高さ (調整用)
    constexpr float   CHEST_Z  = 120.f;

    // ---- ACharacter ----
    constexpr uint64_t AC_Mesh           = 0x370; // USkeletalMeshComponent*

    // ---- ACyCharacterBase (実プレイヤーキャラ) ----
    constexpr uint64_t CY_BasePlayerState    = 0x728;
    constexpr uint64_t CY_LifeComponent      = 0x840; // UCyLifeComponent*
    constexpr uint64_t CY_LifeStateComponent = 0x8B8; // 実行時特定 (ptr→obj+0x368=int 1-6)
    constexpr uint64_t CY_AbilitySystem      = 0x880; // 実行時特定 (ptr→ASC→SpawnedAttr+0x1C0)
    constexpr uint64_t CY_AttributeTeamID    = 0x880; // 旧値無効 → PlayerState+0x238を使う
    constexpr uint64_t CY_SpineBoneComp      = 0x8D8; // USceneComponent* (骨追従)
    constexpr uint64_t CY_RootBoneComp       = 0x8E0;
    constexpr uint64_t CY_UpperBodyComp      = 0x8E8;
    constexpr uint64_t CY_BigHeadBoneComp    = 0x8F0;
    constexpr uint64_t CY_Flags2D            = 0xA58; // bWantsToFly2D/Walk2D/Wall2D bits
    constexpr uint64_t CY_SimProxyWalk2D     = 0xA59; // bool 弦化中っぽい

    // ---- UCyLifeStateComponent ----
    constexpr uint64_t LS_RunningStateType = 0x368; // ELifeStateType: 1-3=生存HP段階, 4=ダウン, 5=死亡

    // ---- UAbilitySystemComponent ----
    constexpr uint64_t ASC_SpawnedAttributes = 0x1C0; // TArray<UAttributeSet*>

    // ---- AttributeSet (実機確定 2025/12/23: BP_Character_Michele_C HP=130/Armor=80) ----
    // SpawnedAttributes内で HealthMax(0x90) が 50..2000 のセットを
    // 実行時に選ぶ — attr indexの当てっこを廃止 (キャラで構成が違う)
    constexpr uint64_t AS_HealthB        = 0x80; // Health.BaseValue (実測確定: 旧SDKより+0x10シフト)
    constexpr uint64_t AS_Health         = 0x84; // Health.CurrentValue (表示HP)
    constexpr uint64_t AS_HealthMax      = 0x90; // HealthMax.BaseValue
    constexpr uint64_t AS_ArmorB         = 0xA0; // Armor.BaseValue
    constexpr uint64_t AS_Armor          = 0xA4; // Armor.CurrentValue
    constexpr uint64_t AS_ArmorMax       = 0xB0; // ArmorMax.BaseValue
    constexpr uint64_t AS_ExtraArmor     = 0xC4; // ExtraArmor.CurrentValue
    constexpr uint64_t AS_ExtraArmorMax  = 0xD0; // ExtraArmorMax.BaseValue
    constexpr uint64_t AS_TotalHealthMax = 0xF0; // TotalHealthMax.BaseValue

    // ---- USkeletalMeshComponent ----
    // 実行時確定 2025/12/23: 全pawnでcount=79のTArray<FTransform>が3箇所 (local/comp-space混在)
    // → 実行時に内容判別してcomponent-space配列を選択する
    constexpr uint64_t SK_BoneCandidates[3] = { 0x7A8, 0x500, 0x4F0 };
    constexpr uint64_t SK_BoneArray        = 0x7A8; // 最有力候補
    constexpr uint64_t SK_RecentlyRendered = 0x647; // bRecentlyRendered bit5 → byte&0x20
    // mesh ComponentToWorld: translation(=pos)が mesh+0x178 で10/10確定
    // → FTransform本体は +0x168 (quat@0x168 trans@0x178 scale@0x184)
    constexpr uint64_t SK_CompToWorld      = 0x168;
}
