#ifdef PSP_PLATFORM

#include "PspPadState.h"
#include <pspctrl.h>
#include <cmath>
#include <algorithm>

#include "platform/Input.h"
#include "platform/time.h"
#include "lwjgl/Mouse.h"
#include "lwjgl/Keyboard.h"
#include "net/minecraft/src/Minecraft.h"
#include "net/minecraft/src/GuiScreen.h"
#include "net/minecraft/src/GuiLegacyCreative.h"
#include "net/minecraft/src/EntityPlayerSP.h"
#include "net/minecraft/src/PlayerController.h"
#include "net/minecraft/src/legacy/LegacyCraftingScreen.h"

static int s_pspControlScheme = 0; // 0 = Classic PSP, 1 = PS Vita Style
extern "C" int pspGetControlScheme() { return s_pspControlScheme; }
extern "C" void pspSetControlScheme(int scheme) { s_pspControlScheme = (scheme == 1) ? 1 : 0; }

namespace
{
    static PspPadSnapshot s_snapshot;
    static std::uint32_t s_lastButtons = 0;
    static std::uint32_t s_latchedPressed = 0;

    static int s_cursorX = 240;
    static int s_cursorY = 136;
    static bool s_menuPointerActive = false;
    static float s_deadzoneRadial = 0.25f;

    float applyDeadzone(float value, float deadzone)
    {
        if (std::abs(value) < deadzone)
            return 0.0f;
        value = std::max(-1.0f, std::min(1.0f, value));
        float sign = (value > 0.0f) ? 1.0f : -1.0f;
        return sign * ((std::abs(value) - deadzone) / (1.0f - deadzone));
    }
}

namespace PspPadState
{
    void init()
    {
        sceCtrlSetSamplingCycle(0);
        sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
        s_cursorX = 240;
        s_cursorY = 136;
        s_lastButtons = 0;
        s_latchedPressed = 0;
        s_snapshot.connected = true;
        s_snapshot.held = 0;
        s_snapshot.pressed = 0;
        s_snapshot.released = 0;
        s_snapshot.leftX = 0.0f;
        s_snapshot.leftY = 0.0f;
        lwjgl::Mouse::detail::pushMotion(240, 136, 0, 0);
    }

    void update()
    {
        s_snapshot.connected = true;
        SceCtrlData pad;
        if (sceCtrlPeekBufferPositive(&pad, 1) > 0)
        {
            s_snapshot.held = pad.Buttons;

            std::uint32_t newlyPressed = pad.Buttons & ~s_lastButtons;
            std::uint32_t released = s_lastButtons & ~pad.Buttons;
            s_snapshot.pressed = newlyPressed;
            s_snapshot.released = released;
            s_latchedPressed |= newlyPressed;
            s_lastButtons = pad.Buttons;

            // Map analog stick (-1.0 to 1.0)
            float rawX = (static_cast<float>(pad.Lx) - 128.0f) / 128.0f;
            float rawY = (static_cast<float>(pad.Ly) - 128.0f) / 128.0f;
            s_snapshot.rawLeftX = rawX;
            s_snapshot.rawLeftY = rawY;

            // Configurable radial deadzone + outer saturation (0.92f) renormalized to [0, 1]
            // Eliminates physical PSP analog drift while preserving smooth diagonal control.
            const float mag = std::sqrt(rawX * rawX + rawY * rawY);
            const float DEADZONE_RADIAL = s_deadzoneRadial;
            constexpr float OUTER_SAT = 0.92f;
            if (mag <= DEADZONE_RADIAL)
            {
                s_snapshot.leftX = 0.0f;
                s_snapshot.leftY = 0.0f;
            }
            else
            {
                float norm = (mag - DEADZONE_RADIAL) / (OUTER_SAT - DEADZONE_RADIAL);
                if (norm > 1.0f) norm = 1.0f;
                const float scale = norm / mag;
                s_snapshot.leftX = rawX * scale;
                s_snapshot.leftY = rawY * scale;
            }

            Minecraft* mc = Minecraft::getMinecraft();
            const bool inMenu = (mc != nullptr && mc->currentScreen != nullptr);
            const bool specializedNav = inMenu && mc->currentScreen->usesSpecializedMenuNavigationForPlatform();
            static bool s_wasInMenu = false;

            if (inMenu != s_wasInMenu)
            {
                // Release all inputs when switching between menu and gameplay
                lwjgl::Mouse::detail::pushButton(0, false, s_cursorX, s_cursorY);
                lwjgl::Mouse::detail::pushButton(1, false, s_cursorX, s_cursorY);
                lwjgl::Keyboard::detail::pushKey(1, false);   // Esc
                lwjgl::Keyboard::detail::pushKey(15, false);  // Tab
                lwjgl::Keyboard::detail::pushKey(18, false);  // E
                lwjgl::Keyboard::detail::pushKey(28, false);  // Enter
                lwjgl::Keyboard::detail::pushKey(42, false);  // LShift
                lwjgl::Keyboard::detail::pushKey(46, false);  // C (Crafting)
                lwjgl::Keyboard::detail::pushKey(57, false);  // Space
                lwjgl::Keyboard::detail::pushKey(200, false); // Up
                lwjgl::Keyboard::detail::pushKey(208, false); // Down
                lwjgl::Keyboard::detail::pushKey(203, false); // Left
                lwjgl::Keyboard::detail::pushKey(205, false); // Right
                lwjgl::Mouse::clearDeltas();
                s_menuPointerActive = false;
                s_wasInMenu = inMenu;
            }

            if (inMenu)
            {
                // Analog stick always drives the virtual pointer cursor in menus;
                // D-Pad returns ownership to discrete navigation and hides the cursor.
                const std::uint32_t dpadPressed = newlyPressed & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT);
                if (dpadPressed != 0)
                    s_menuPointerActive = false;

                if (std::abs(s_snapshot.leftX) > 0.01f || std::abs(s_snapshot.leftY) > 0.01f)
                {
                    int oldX = s_cursorX;
                    int oldY = s_cursorY;
                    s_cursorX += static_cast<int>(s_snapshot.leftX * 7.5f);
                    s_cursorY += static_cast<int>(s_snapshot.leftY * 7.5f);
                    s_cursorX = std::max(0, std::min(480, s_cursorX));
                    s_cursorY = std::max(0, std::min(272, s_cursorY));
                    s_menuPointerActive = true;
                    int dx = s_cursorX - oldX;
                    int dy = s_cursorY - oldY;
                    if (dx != 0 || dy != 0)
                    {
                        lwjgl::Mouse::detail::pushMotion(s_cursorX, s_cursorY, dx, dy);
                    }
                }

                if (specializedNav)
                {
                    // Specialized menu navigation with D-Pad repeat; analog stick drives the cursor above.
                    static float s_dpadRepeat = 0.0f;
                    static std::uint32_t s_lastHeldDpad = 0;
                    static uint64_t s_lastMenuTimeUs = 0;

                    uint64_t nowUs = getTimeUS();
                    float dt = (s_lastMenuTimeUs == 0) ? 0.016f : static_cast<float>(nowUs - s_lastMenuTimeUs) / 1000000.0f;
                    s_lastMenuTimeUs = nowUs;
                    if (dt <= 0.0f || dt > 0.1f) dt = 0.016f;

                    constexpr float MENU_NAV_REPEAT_DELAY = 0.32f;
                    constexpr float MENU_NAV_REPEAT_INTERVAL = 0.12f;

                    // D-Pad repeat when held in menus
                    std::uint32_t heldDpad = pad.Buttons & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT);
                    if (heldDpad != 0)
                    {
                        if (heldDpad != s_lastHeldDpad)
                        {
                            s_lastHeldDpad = heldDpad;
                            s_dpadRepeat = MENU_NAV_REPEAT_DELAY;
                        }
                        else
                        {
                            s_dpadRepeat -= dt;
                            if (s_dpadRepeat <= 0.0f)
                            {
                                s_latchedPressed |= heldDpad;
                                s_dpadRepeat = MENU_NAV_REPEAT_INTERVAL;
                            }
                        }
                    }
                    else
                    {
                        s_lastHeldDpad = 0;
                        s_dpadRepeat = 0.0f;
                    }

                    // When analog pointer owns the menu, Cross clicks via mouse and must NOT
                    // also trigger discrete activateSelection() (prevents double activation).
                    if (s_menuPointerActive)
                    {
                        if (newlyPressed & PSP_CTRL_CROSS)
                            lwjgl::Mouse::detail::pushButton(0, true, s_cursorX, s_cursorY);
                        if (released & PSP_CTRL_CROSS)
                            lwjgl::Mouse::detail::pushButton(0, false, s_cursorX, s_cursorY);
                        s_latchedPressed &= ~PSP_CTRL_CROSS;
                    }
                }
                else
                {
                    // Suppress synthetic arrow keys when ContainerSlotNavigator or VirtualKeyboard
                    // owns D-pad input (they read platformTextInputSnapshot directly, preventing double stepping).
                    if (!platformContainerNavigationActive() && !platformTextInputExclusive())
                    {
                        if (newlyPressed & PSP_CTRL_UP)    lwjgl::Keyboard::detail::pushKey(200, true);
                        if (released & PSP_CTRL_UP)        lwjgl::Keyboard::detail::pushKey(200, false);
                        if (newlyPressed & PSP_CTRL_DOWN)  lwjgl::Keyboard::detail::pushKey(208, true);
                        if (released & PSP_CTRL_DOWN)      lwjgl::Keyboard::detail::pushKey(208, false);
                        if (newlyPressed & PSP_CTRL_LEFT)  lwjgl::Keyboard::detail::pushKey(203, true);
                        if (released & PSP_CTRL_LEFT)      lwjgl::Keyboard::detail::pushKey(203, false);
                        if (newlyPressed & PSP_CTRL_RIGHT) lwjgl::Keyboard::detail::pushKey(205, true);
                        if (released & PSP_CTRL_RIGHT)     lwjgl::Keyboard::detail::pushKey(205, false);
                    }

                    // Cross/Square: Left/Right Click (suppressed while VirtualKeyboard owns input
                    // so pressing Cross/Square doesn't click outside GuiEditSign's 1x1 GuiTextField).
                    if (!platformTextInputExclusive())
                    {
                        if (newlyPressed & PSP_CTRL_CROSS)
                            lwjgl::Mouse::detail::pushButton(0, true, s_cursorX, s_cursorY);
                        if (released & PSP_CTRL_CROSS)
                            lwjgl::Mouse::detail::pushButton(0, false, s_cursorX, s_cursorY);
                    }

                    // L / R Triggers: wheel scroll except in Legacy Creative where L/R switch category tabs.
                    const bool inLegacyCreative = (dynamic_cast<GuiLegacyCreative*>(mc->currentScreen) != nullptr);
                    if (!inLegacyCreative)
                    {
                        if (newlyPressed & PSP_CTRL_LTRIGGER)
                            lwjgl::Mouse::detail::pushWheel(1, s_cursorX, s_cursorY);
                        if (newlyPressed & PSP_CTRL_RTRIGGER)
                            lwjgl::Mouse::detail::pushWheel(-1, s_cursorX, s_cursorY);
                    }

                    // Circle: Back / Cancel / Escape
                    if (newlyPressed & PSP_CTRL_CIRCLE)
                        lwjgl::Keyboard::detail::pushKey(1, true);
                    if (released & PSP_CTRL_CIRCLE)
                        lwjgl::Keyboard::detail::pushKey(1, false);

                    // Square: Right Click (e.g. split stack in inventory; suppressed during VirtualKeyboard)
                    if (!platformTextInputExclusive())
                    {
                        if (newlyPressed & PSP_CTRL_SQUARE)
                            lwjgl::Mouse::detail::pushButton(1, true, s_cursorX, s_cursorY);
                        if (released & PSP_CTRL_SQUARE)
                            lwjgl::Mouse::detail::pushButton(1, false, s_cursorX, s_cursorY);
                    }

                    // Triangle: Quick-move / Shift
                    if (newlyPressed & PSP_CTRL_TRIANGLE)
                        lwjgl::Keyboard::detail::pushKey(42, true);
                    if (released & PSP_CTRL_TRIANGLE)
                        lwjgl::Keyboard::detail::pushKey(42, false);

                    // Start: Return
                    if (newlyPressed & PSP_CTRL_START)
                        lwjgl::Keyboard::detail::pushKey(28, true);
                    if (released & PSP_CTRL_START)
                        lwjgl::Keyboard::detail::pushKey(28, false);

                    // Select: Tab
                    if (newlyPressed & PSP_CTRL_SELECT)
                        lwjgl::Keyboard::detail::pushKey(15, true);
                    if (released & PSP_CTRL_SELECT)
                        lwjgl::Keyboard::detail::pushKey(15, false);
                }
            }
            else // in gameplay
            {
                // R Trigger: Attack / Mine (Left Click / Button 0)
                if (newlyPressed & PSP_CTRL_RTRIGGER)
                    lwjgl::Mouse::detail::pushButton(0, true, 0, 0);
                if (released & PSP_CTRL_RTRIGGER)
                    lwjgl::Mouse::detail::pushButton(0, false, 0, 0);

                // L Trigger: Use Item / Place Block (Right Click / Button 1)
                if (newlyPressed & PSP_CTRL_LTRIGGER)
                    lwjgl::Mouse::detail::pushButton(1, true, 0, 0);
                if (released & PSP_CTRL_LTRIGGER)
                    lwjgl::Mouse::detail::pushButton(1, false, 0, 0);

                // L + R together: open 2x2 Crafting (Classic) or Inventory (Vita style)
                {
                    static bool s_lrComboHeld = false;
                    const bool bothLR = ((pad.Buttons & PSP_CTRL_LTRIGGER) != 0 && (pad.Buttons & PSP_CTRL_RTRIGGER) != 0);
                    if (bothLR && !s_lrComboHeld)
                    {
                        s_lrComboHeld = true;
                        lwjgl::Mouse::detail::pushButton(0, false, 0, 0);
                        lwjgl::Mouse::detail::pushButton(1, false, 0, 0);
                        if (s_pspControlScheme == 1)
                        {
                            lwjgl::Keyboard::detail::pushKey(18, true);
                        }
                        else if (mc != nullptr && mc->playerController != nullptr &&
                                 !mc->playerController->isInCreativeMode() &&
                                 mc->thePlayer != nullptr && mc->theWorld != nullptr)
                        {
                            mc->displayGuiScreen(new LegacyCraftingScreen(
                                mc->thePlayer->inventory, mc->theWorld, 0, 0, 0, true, mc->thePlayer));
                        }
                    }
                    else if (!bothLR && s_lrComboHeld)
                    {
                        s_lrComboHeld = false;
                        if (s_pspControlScheme == 1)
                            lwjgl::Keyboard::detail::pushKey(18, false);
                    }
                }

                // D-Pad Up: Jump (Classic) or Crafting 2x2 (Vita style)
                if (newlyPressed & PSP_CTRL_UP)
                {
                    if (s_pspControlScheme == 1 && mc != nullptr && mc->playerController != nullptr &&
                        !mc->playerController->isInCreativeMode() &&
                        mc->thePlayer != nullptr && mc->theWorld != nullptr)
                    {
                        mc->displayGuiScreen(new LegacyCraftingScreen(
                            mc->thePlayer->inventory, mc->theWorld, 0, 0, 0, true, mc->thePlayer));
                    }
                    else if (s_pspControlScheme == 0)
                    {
                        lwjgl::Keyboard::detail::pushKey(57, true);
                    }
                }
                if (released & PSP_CTRL_UP)
                    lwjgl::Keyboard::detail::pushKey(57, false);

                // D-Pad Down: Sneak (LShift / Key 42)
                if (newlyPressed & PSP_CTRL_DOWN)
                    lwjgl::Keyboard::detail::pushKey(42, true);
                if (released & PSP_CTRL_DOWN)
                    lwjgl::Keyboard::detail::pushKey(42, false);

                // D-Pad Left: Hotbar Previous (Wheel +1)
                if (newlyPressed & PSP_CTRL_LEFT)
                    lwjgl::Mouse::detail::pushWheel(1, 0, 0);

                // D-Pad Right: Hotbar Next (Wheel -1)
                if (newlyPressed & PSP_CTRL_RIGHT)
                    lwjgl::Mouse::detail::pushWheel(-1, 0, 0);

                // Select: Inventory (Classic) or Jump (Vita style); R+SELECT=F3, L+SELECT=F5
                if (newlyPressed & PSP_CTRL_SELECT)
                {
                    if (pad.Buttons & PSP_CTRL_RTRIGGER)
                    {
                        lwjgl::Mouse::detail::pushButton(0, false, 0, 0);
                        lwjgl::Keyboard::detail::pushKey(lwjgl::Keyboard::KEY_F3, true);
                        lwjgl::Keyboard::detail::pushKey(lwjgl::Keyboard::KEY_F3, false);
                    }
                    else if (pad.Buttons & PSP_CTRL_LTRIGGER)
                    {
                        lwjgl::Keyboard::detail::pushKey(63, true);
                        lwjgl::Keyboard::detail::pushKey(63, false);
                    }
                    else if (s_pspControlScheme == 1)
                    {
                        lwjgl::Keyboard::detail::pushKey(57, true);
                    }
                    else
                    {
                        lwjgl::Keyboard::detail::pushKey(18, true);
                    }
                }
                if (released & PSP_CTRL_SELECT)
                {
                    lwjgl::Keyboard::detail::pushKey(18, false);
                    lwjgl::Keyboard::detail::pushKey(57, false);
                }

                // Start: Pause / Menu (Escape / Key 1)
                if (newlyPressed & PSP_CTRL_START)
                    lwjgl::Keyboard::detail::pushKey(1, true);
                if (released & PSP_CTRL_START)
                    lwjgl::Keyboard::detail::pushKey(1, false);
            }
        }
    }

    const PspPadSnapshot& getSnapshot()
    {
        return s_snapshot;
    }

    std::uint32_t consumePressed()
    {
        std::uint32_t pressed = s_latchedPressed;
        s_latchedPressed = 0;
        return pressed;
    }

    void clearLatches()
    {
        s_latchedPressed = 0;
    }

    int getCursorX()
    {
        return s_cursorX;
    }

    int getCursorY()
    {
        return s_cursorY;
    }

    void setCursorPosition(int x, int y)
    {
        s_cursorX = std::max(0, std::min(480, x));
        s_cursorY = std::max(0, std::min(272, y));
        lwjgl::Mouse::setCursorPosition(s_cursorX, 272 - s_cursorY - 1);
    }

    bool isMenuPointerActive()
    {
        return s_menuPointerActive;
    }

    void setDeadzone(float deadzone)
    {
        s_deadzoneRadial = std::max(0.05f, std::min(0.60f, deadzone));
    }
}

#endif // PSP_PLATFORM
