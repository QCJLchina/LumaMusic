import React from 'react';
import { ExternalLink } from 'lucide-react';
import { useTranslation } from 'react-i18next';
import { Button, Progress, Reveal, Row } from '../kit';
import { useSettingsPage } from './settingsPageContext';

// Settings and Help use the same release page as the desktop updater.
type FoundUpdateRowProps = {
    /** Under the row above it: indented. */
    sub?: boolean;
};

export const FoundUpdateRow: React.FC<FoundUpdateRowProps> = ({ sub }) => {
    const { t } = useTranslation();
    const update = useSettingsPage().viewProps.desktop.model;
    const { electronSettings, updateStatus } = update;
    const version = updateStatus?.availableVersion;
    const autoUpdateSupported = Boolean(updateStatus?.autoUpdateSupported);
    const isDownloading = updateStatus?.status === 'downloading';
    const isDownloaded = updateStatus?.status === 'downloaded';
    const isLinuxBuild = updateStatus?.platform === 'linux';
    // What a found version needs from the listener where the app cannot update itself.
    const manualNotice = updateStatus?.platform === 'darwin'
        ? t('options.macManualUpdateNotice')
        : isLinuxBuild
            ? t('options.linuxManualUpdateNotice')
            : autoUpdateSupported ? null : t('options.manualUpdateNotice');

    // The updater gives no usable percent while it does not know the size.
    const reported = updateStatus?.downloadProgress?.percent;
    const percent = typeof reported === 'number' && Number.isFinite(reported) ? reported : 0;

    return (
        <Reveal when={Boolean(version)}>
            <Row sub={sub} notice={t('options.newVersionFound', { version: version ?? '' })}>
                <Button icon={ExternalLink} onClick={() => void window.electron?.openUpdateReleasePage(version)}>
                    {t(autoUpdateSupported ? 'options.githubRelease' : 'options.fullInstallerGithub')}
                </Button>
                {autoUpdateSupported && isDownloading && (
                    <Progress value={percent / 100}>
                        {t('options.downloadingProgress', { percent: Math.round(percent) })}
                    </Progress>
                )}
                {autoUpdateSupported && !electronSettings.ENABLE_AUTO_UPDATE && !isDownloading && !isDownloaded && (
                    <Button variant="primary" onClick={() => void update.onDownloadUpdate()} disabled={!update.canDownloadUpdate}>
                        {t('options.downloadUpdate')}
                    </Button>
                )}
                {autoUpdateSupported && isDownloaded && (
                    <Button variant="primary" onClick={() => void update.onInstallUpdate()}>{t('options.restartToInstallUpdate')}</Button>
                )}
            </Row>
            {manualNotice && <Row sub notice={manualNotice} />}
        </Reveal>
    );
};

export default FoundUpdateRow;
