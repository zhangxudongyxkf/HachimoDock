

import React, { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  CheckCircle,
  Pause,
  Play,
  Repeat2,
  AudioLines,
  Code,
  Loader,
  Timer,
  UploadCloud,
  X,
} from "lucide-react";
import {
  appearanceById,
  channelLabelForId,
} from "../lib/agent-appearance-config.js";
import { BUILTIN_TERRIER_APPEARANCE_ID } from "../lib/builtin-appearances.js";
import {
  APPEARANCE_SYNC_CANCELLED_MESSAGE,
  APPEARANCE_CHANGE_USB_REQUIRED_MESSAGE,
  FOLLOW_ASSIGNMENT_BUSY_MESSAGE,
} from "../lib/desktop-pet-assignment.js";
import {
  describeAppearanceOutcome,
  describeTransferProgress,
  estimateTransferRate,
  normalizeTransferProgress,
  recordTransferSample,
  shouldToastSettledAppearance,
} from "../lib/appearance-transfer-progress.js";
import AppearancePreview from "../AppearancePreview.jsx";
import { resolveDashboardPreviewMedia } from "../lib/appearance-preview.js";
import { useDeviceContext } from "../shell/DeviceContext.jsx";
import { useDialogFocus } from "../component-center/use-dialog-focus.js";
import Card from "../shell/Card.jsx";
import { appearanceStateLabel } from "../lib/appearance-state-label.js";
import Button from "../shell/Button.jsx";
import { useToast } from "../shell/ToastStack.jsx";
import DevinConfigurationButton from "./DevinConfigurationButton.jsx";

function appearanceKindLabel(appearance) {
  if (appearance?.type === "codex-import") return "Codex pet";
  if (appearance?.type === "builtin") return "内置";
  return "自定义";
}

const nowMs = () => (typeof performance !== "undefined" && typeof performance.now === "function"
  ? performance.now() : Date.now());

/**
 * Accumulate device-reported transfer samples between progress entries and expose the
 * resulting estimate. Samples are keyed by the progress entry identity, so a new
 * switch never inherits the previous transfer's rate history.
 */
function useTransferProgress(appearanceSync, syncing) {
  const historyRef = useRef({ key: null, samples: [] });
  const progress = appearanceSync?.progress || null;
  const progressKey = progress
    ? `${appearanceSync?.appearanceId || ""}|${progress.stage || progress.type || ""}`
    : null;
  if (progressKey !== historyRef.current.key) {
    historyRef.current = { key: progressKey, samples: [] };
  }
  const { bytes } = normalizeTransferProgress(progress || {});
  if (bytes && syncing) {
    historyRef.current.samples = recordTransferSample(historyRef.current.samples, bytes, nowMs());
  }
  const rate = bytes ? estimateTransferRate(historyRef.current.samples, bytes) : null;
  const view = describeTransferProgress(progress || {}, progress || {}, rate);
  return { progress: view, bytes, rate };
}

export default function ChannelMatrixCard({ children, subtitle, actions, onOpenPersona }) {
  const {
    appearances,
    enabledAgents,
    agentOptions,
    agentScan,
    currentDisplay,
    usb,
    wifi,
    appearanceSync,
    appearanceSettled,
    refreshAppearances,
    applyDesktopPet,
    retryAppearanceSwitch,
    acknowledgeAppearanceSettled,
    rememberAgent, enableQueuedAgent, removeQueuedAgent,
    cancelAppearanceSync,

  } = useDeviceContext();
  const { push } = useToast();

  const [pickerState, setPickerState] = useState(null); // { agentId }
  const syncing = appearanceSync?.pending === true;
  const { progress: transferProgress } = useTransferProgress(appearanceSync, syncing);
  const syncProgress = appearanceSync?.progress ? transferProgress : null;

  const visibleAgents = useMemo(() => agentOptions.filter((agent) => agent?.id), [agentOptions]);
  const activeAgentId = currentDisplay.agentId;
  const canFollow = Boolean(usb?.connected || wifi);

  const closePicker = useCallback(() => setPickerState(null), []);

  const openPicker = useCallback((agentId) => {
    setPickerState({ agentId });
    refreshAppearances().catch((error) => {
      console.warn("[ChannelMatrixCard] appearance refresh failed", error);
    });
  }, [refreshAppearances]);

  const mountedRef = useRef(true);
  const inlineSwitchPendingRef = useRef(false);
  useEffect(() => {
    mountedRef.current = true;
    return () => { mountedRef.current = false; };
  }, []);

  // Failure toast → retry entry. The retry re-enters the same explicit switch, which
  // DeviceContext only runs while the failed device session is still current; this
  // keeps the toast open long enough for a slow link.
  const handleRetryAppearance = useCallback(async (appearanceId, appearanceName) => {
    inlineSwitchPendingRef.current = true;
    try {
      const { notice } = await retryAppearanceSwitch(appearanceId);
      if (!mountedRef.current) return;
      acknowledgeAppearanceSettled?.();
      push({
        tone: "success",
        title: `已切换形象：${appearanceName || ""}`.trim(),
        message: notice || "设备已确认新形象生效",
      });
    } catch (err) {
      if (!mountedRef.current) return;
      acknowledgeAppearanceSettled?.();
      const msg = err?.message || String(err);
      push(describeAppearanceOutcome({
        ok: false,
        appearanceName,
        errorMessage: msg,
        tone: msg === APPEARANCE_CHANGE_USB_REQUIRED_MESSAGE ? "warning" : "error",
        retry: () => { void handleRetryAppearanceRef.current?.(appearanceId, appearanceName); },
      }));
    } finally {
      inlineSwitchPendingRef.current = false;
    }
  }, [acknowledgeAppearanceSettled, push, retryAppearanceSwitch]);
  const handleRetryAppearanceRef = useRef(handleRetryAppearance);
  handleRetryAppearanceRef.current = handleRetryAppearance;

  const handleConfirmAppearance = useCallback(async (appearance) => {
    if (!appearance?.id) return;
    closePicker();
    inlineSwitchPendingRef.current = true;
    try {
      const { notice } = await applyDesktopPet(appearance, {
        initialProgress: {
          text: `正在核对设备上的「${appearance.name}」…`,
          percent: 0,
          indeterminate: true,
        },
      });
      if (!mountedRef.current) return;
      // Clear provider-level settled state now that this view reported it inline,
      // so returning to the dashboard later never replays the same toast.
      acknowledgeAppearanceSettled?.();
      // A switch this view started always reports its own result here, even though
      // DeviceContext also publishes it for views the user has already left.
      push({ tone: "success", title: `已切换形象：${appearance.name}`, message: notice || "设备已确认新形象生效" });
    } catch (err) {
      const msg = err?.message || String(err);
      if (msg === FOLLOW_ASSIGNMENT_BUSY_MESSAGE || err?.superseded === true) {
        // The picker locks during a transfer, so this is only a race; never queue a second transfer.
        push({ tone: "warning", title: "已有形象切换正在处理", message: "请等待当前切换结束后再试。" });
        return;
      }
      if (msg === APPEARANCE_SYNC_CANCELLED_MESSAGE) {
        push({ tone: "warning", title: "形象传输已中断", message: "已停止本次操作。" });
        return;
      }
      if (!mountedRef.current) return;
      acknowledgeAppearanceSettled?.();
      push(describeAppearanceOutcome({
        ok: false,
        appearanceName: appearance.name,
        errorMessage: msg,
        tone: msg === APPEARANCE_CHANGE_USB_REQUIRED_MESSAGE ? "warning" : "error",
        retry: () => { void handleRetryAppearance(appearance.id, appearance.name); },
      }));
    } finally {
      inlineSwitchPendingRef.current = false;
    }
  }, [acknowledgeAppearanceSettled, applyDesktopPet, closePicker, handleRetryAppearance, push]);

  // Escalate a device-confirmed outcome from any other view (gallery, another tab) into
  // a toast. Consumes only the newest settled entry, exactly once — and clears it in
  // DeviceContext so navigating away and returning to Home never re-toasts it.
  const consumedSettledRef = useRef(0);
  useEffect(() => {
    if (!appearanceSettled?.seq || consumedSettledRef.current === appearanceSettled.seq) return;
    consumedSettledRef.current = appearanceSettled.seq;
    acknowledgeAppearanceSettled?.(appearanceSettled.seq);
    if (inlineSwitchPendingRef.current) return;
    if (!shouldToastSettledAppearance(appearanceSettled)) return;
    push(describeAppearanceOutcome({
      ...appearanceSettled,
      tone: "error",
      retry: appearanceSettled.ok === true ? null
        : () => { void handleRetryAppearanceRef.current?.(appearanceSettled.appearanceId, appearanceSettled.appearanceName); },
    }));
  }, [acknowledgeAppearanceSettled, appearanceSettled, push]);

  const changeFollow = async (operation, id) => {
    try {
      await operation(id);
    } catch (error) {
      push({ tone: "warning", title: "未能更改跟随", message: error?.message || String(error) });
    }
  };

  const handleCancelAppearanceSync = useCallback(async () => {
    try {
      await cancelAppearanceSync();
    } catch (error) {
      push({
        tone: "error",
        title: "无法中断形象传输",
        message: error?.message || String(error),
      });
    }
  }, [cancelAppearanceSync, push]);

  const appearance = currentDisplay.appearance;
  const media = resolveDashboardPreviewMedia(appearance);
  let pickerHint = "";
  if (syncing) pickerHint = "形象正在传输，完成后才能更换；请勿重复点击。";
  else if (!activeAgentId) pickerHint = agentScan?.scannedAt && !agentScan.detectedCount
    ? "安装 Agent 后，点击重新扫描。" : "先在下方选择要跟随的 Agent。";
  else if (!canFollow) pickerHint = "设备连接 USB 或 Wi-Fi 后可更换形象。";
  const [playing, setPlaying] = useState(() => !window.matchMedia("(prefers-reduced-motion: reduce)").matches);

  return (<>
    {children}
    {appearance && <section className="companion-hero" aria-label="当前跟随的桌宠">
      <div>
        <span className="kicker">{currentDisplay.appearanceUnverified ? "已配置形象 · 待设备确认" : "当前形象"}</span>
        <h2>{appearance.name}</h2>
        {activeAgentId && (enabledAgents.size <= 1 ? (
          <div className="meta">正在跟随<strong>{currentDisplay.channelLabel}</strong></div>
        ) : (
          <div className="companion-follow">
            <span className="companion-follow__label" id="companion-follow-label">正在跟随</span>
            <div className="companion-follow__options" role="group" aria-labelledby="companion-follow-label">
              {[...enabledAgents].map(id => (
                <button key={id} type="button" className="companion-follow__option"
                  aria-pressed={id === activeAgentId} onClick={() => changeFollow(rememberAgent, id)}>
                  {channelLabelForId(agentOptions, id)}
                </button>
              ))}
            </div>
          </div>
        ))}
        {!activeAgentId && agentScan?.scannedAt > 0 && !agentScan.detectedCount && <p className="meta">暂无可跟随的 Agent</p>}
        <div className="companion-hero__actions">
          <button type="button" className="action" onClick={() => onOpenPersona(appearance)} aria-haspopup="dialog">
            <AudioLines size={15} /> 人设和声音
          </button>
          <button type="button" className="companion-hero__switch" onClick={() => openPicker(activeAgentId)}
            disabled={Boolean(pickerHint)} aria-busy={syncing || undefined}
            aria-describedby={pickerHint ? "appearance-picker-hint" : undefined}>
            {syncing ? <Loader size={15} className="spin" /> : <Repeat2 size={15} />}
            {syncing ? "形象传输中…" : "更换形象"}
          </button>
        </div>
        {pickerHint && <p id="appearance-picker-hint" className="muted small">{pickerHint}</p>}
      </div>
      <figure className="screen">
        <div className="film">
          <AppearancePreview key={appearance.id} media={media} playing={playing} className="companion-media" />
          {media.kind === "video" && <button type="button" aria-label={playing ? "暂停预览" : "播放预览"}
            onClick={() => setPlaying(value => !value)}>
            {playing ? <Pause size={14} /> : <Play size={14} />}
          </button>}
        </div>
        <figcaption><span>{media.kind === "video" ? "动作预览" : "形象预览"}</span>
          {media.kind === "video" && <span>{appearanceStateLabel(media.label)}</span>}</figcaption>
      </figure>
    </section>}
    <Card subtitle={subtitle} actions={actions}>
    <div className="channel-matrix" role="region" aria-label="选择跟随的 Agent">
      {syncProgress && (
        <div className="channel-matrix-sync" aria-live="polite">
          <div className="channel-matrix-sync__copy">
            {syncProgress.indeterminate ? <Loader size={15} className="spin" /> : <UploadCloud size={15} />}
            <div>
              <strong>
                {syncProgress.followOnly ? "正在切换跟随"
                  : syncProgress.bytes ? "正在切换形象 · 形象素材传输中" : "正在切换形象"}
              </strong>
              <span title={syncProgress.text}>{syncProgress.text}</span>
            </div>
          </div>
          {!syncProgress.indeterminate && <div className="channel-matrix-sync__meter">
            <span>{syncProgress.percent}%</span>
            <div className="channel-matrix-sync__bar" role="progressbar"
              aria-label="形象素材传输进度" aria-valuemin={0} aria-valuemax={100}
              aria-valuenow={syncProgress.percent}>
              <span style={{ "--sync-progress": `${syncProgress.percent}%` }} />
            </div>
          </div>}
          {syncProgress.remainingText && <div className="channel-matrix-sync__eta" title={`当前速率 ${syncProgress.rateText}`}>
            <Timer size={13} />
            <span>{syncProgress.remainingText}</span>
            {syncProgress.rateText && <em>{syncProgress.rateText}</em>}
          </div>}
          {!syncProgress.followOnly && <Button
            className="channel-matrix-sync__cancel"
            variant="danger"
            size="small"
            loading={appearanceSync?.cancelling === true}
            loadingLabel="正在中断…"
            onClick={handleCancelAppearanceSync}
            aria-label={syncProgress.indeterminate ? "取消形象切换" : "中断形象传输"}
          >
            <X size={14} />
            {syncProgress.indeterminate ? "取消切换" : "中断传输"}
          </Button>}
        </div>
      )}

      {visibleAgents.length === 0 ? (
        <div className="channel-matrix__empty">暂时无法读取本机 Agent 列表。</div>
      ) : (
        <div className="channel-matrix__rows">
          {visibleAgents.map((agent) => {
            const isFollowed = enabledAgents.has(agent.id);
            const isCurrentTarget = isFollowed && activeAgentId === agent.id;
            const isDetected = agent.detected === true;
            return (
              <article
                key={agent.id}
                className={`channel-row${isFollowed ? " is-active" : ""}${isCurrentTarget ? " is-current-target" : ""}${isDetected ? "" : " is-undetected"}`}
                aria-current={activeAgentId === agent.id ? "true" : undefined}
              >
                <div className="channel-row__channel">
                  <span className="channel-row__icon"><Code size={16} /></span>
                  <div className="channel-row__label">
                    <strong>{agent.label}</strong>
                    <span className="channel-row__status" title={agent.detail || undefined}>
                      {isCurrentTarget
                        ? "当前操控目标"
                        : isFollowed
                          ? "已在跟随队列"
                          : agent.builtin
                            ? "内置跟随目标"
                            : isDetected
                              ? "已检测"
                              : "未检测到客户端或 CLI"}
                    </span>
                  </div>
                </div>

                {agent.id === "devin" && (
                  <div className="channel-row__settings">
                    <DevinConfigurationButton disabled={!isDetected} />
                  </div>
                )}

                <div className="channel-row__follow">
                  {isFollowed ? (
                    enabledAgents.size === 1 ? (
                      <span className="channel-row__follow-current">已跟随</span>
                    ) : (
                      <>
                        {!isCurrentTarget && (
                          <button
                            type="button"
                            className="btn-ghost btn-sm channel-row__target-button"
                            onClick={() => changeFollow(rememberAgent, agent.id)}
                          >
                            设为当前
                          </button>
                        )}
                        <button
                          type="button"
                          className="btn-secondary btn-sm"
                          onClick={() => changeFollow(removeQueuedAgent, agent.id)}
                        >
                          取消跟随
                        </button>
                      </>
                    )
                  ) : !isDetected ? (
                    <span
                      className="channel-row__unavailable"
                      title="安装对应客户端或 CLI 后重新扫描"
                    >
                      不可用
                    </span>
                  ) : (
                    <button
                      type="button"
                      className="btn-secondary btn-sm channel-row__follow-button"
                      onClick={() => changeFollow(enableQueuedAgent, agent.id)}
                      disabled={syncing || enabledAgents.size >= 3}
                      title={enabledAgents.size >= 3 ? "最多跟随 3 个 Agent" : ""}
                    >
                      跟随
                    </button>
                  )}
                </div>
              </article>
            );
          })}
        </div>
      )}

      {pickerState && (
        <AgentAppearancePickerModal
          appearances={appearances}
          selectedAppearanceId={appearance?.id}
          syncing={syncing}
          onClose={closePicker}
          onConfirm={handleConfirmAppearance}
        />
      )}

    </div>
    </Card>
  </>);
}

function AgentAppearancePickerModal({
  appearances,
  selectedAppearanceId,
  syncing,
  onClose,
  onConfirm,
}) {
  const [selectedId, setSelectedId] = useState(selectedAppearanceId || BUILTIN_TERRIER_APPEARANCE_ID);
  const selected = appearanceById(appearances, selectedId);
  const canConfirm = Boolean(selected) && !syncing;

  const dialogRef = useDialogFocus(onClose, syncing);
  return (
    <div className="modal-backdrop" onClick={syncing ? undefined : onClose}>
      <div ref={dialogRef} role="dialog" aria-modal="true" aria-label="更换形象" tabIndex={-1}
        className="modal-card modal-card--formosa-picker" onClick={(event) => event.stopPropagation()}>
        <div className="modal-header">
          <div>
            <h3 className="modal-title">更换形象</h3>
            <div className="modal-subtitle">
              所有已跟随的 Agent 共用这个形象、人设和声音。
            </div>
          </div>
          <button className="icon-btn" onClick={onClose} aria-label="关闭" disabled={syncing}>
            <X size={16} />
          </button>
        </div>
        <div className="modal-body">
          {syncing && (
            <div className="message-banner message-banner--info formosa-picker__lock" role="status">
              形象正在传输，已锁定重复提交。请稍候，完成后可再次更换。
            </div>
          )}
          <div className="formosa-picker__grid">
            {appearances.map((row) => (
              <button
                type="button"
                key={row.id}
                data-card-surface="" className={`formosa-picker__option${selectedId === row.id ? " is-selected" : ""}`}
                onClick={() => setSelectedId(row.id)}
                disabled={syncing}
              >
                <div className="formosa-picker__stage" aria-hidden="true">
                <AppearancePreview
                  media={resolveDashboardPreviewMedia(row)}
                  className="formosa-picker__media"
                  emptyClassName="formosa-picker__media formosa-picker__media--empty"
                  playing={false}
                />
                </div>
                <div className="formosa-picker__copy">
                  <strong>{row.name}</strong>
                  <span>{appearanceKindLabel(row)}</span>
                </div>
                {selectedId === row.id && <CheckCircle className="formosa-picker__check" size={16} />}
              </button>
            ))}
          </div>
        </div>
        <div className="modal-footer">
          <button className="btn-secondary" type="button" onClick={onClose} disabled={syncing}>
            取消
          </button>
          <button
            className="btn-primary"
            type="button"
            onClick={() => selected && onConfirm(selected)}
            disabled={!canConfirm}
          >
            {syncing ? <Loader size={14} className="spin" /> : <UploadCloud size={14} />}
            {syncing ? "传输中…" : "确认"}
          </button>
        </div>
      </div>
    </div>
  );
}
