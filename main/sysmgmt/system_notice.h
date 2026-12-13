#pragma once

/** @brief 通过显示门面更新提示与表情，可从后台任务调用 */
void UiShowSystemAlert(const char* status, const char* message, const char* emotion = "");

/** @brief 恢复空闲时钟或固定文案 */
void UiRestoreIdleStatus();

/** @brief 在空闲状态恢复时钟 */
void UiDismissSystemAlert();

/** @brief 恢复配网状态提示 */
void UiRestoreProvisioningStatus();
