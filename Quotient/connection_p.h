// SPDX-FileCopyrightText: 2016 Kitsune Ral <Kitsune-Ral@users.sf.net>
// SPDX-FileCopyrightText: 2017 Roman Plášil <me@rplasil.name>
// SPDX-FileCopyrightText: 2019 Ville Ranki <ville.ranki@iki.fi>
// SPDX-FileCopyrightText: 2019 Alexey Andreyev <aa13q@ya.ru>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "avatar.h"
#include "connection.h"
#include "connectiondata.h"
#include "ranges_extras.h"
#include "settings.h"
#include "syncdata.h"
#include "e2ee/e2ee_common.h"

#include "csapi/account-data.h"
#include "csapi/capabilities.h"
#include "csapi/keys.h"
#include "csapi/logout.h"
#include "csapi/versions.h"
#include "csapi/wellknown.h"

#include "crypto-sdk/lib.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QPointer>
#include <QtCore/QQueue>

namespace Quotient {

class Q_DECL_HIDDEN Quotient::Connection::Private {
public:
    explicit Private(std::unique_ptr<ConnectionData>&& connection)
        : data(std::move(connection))
    {}

    Connection* q = nullptr;
    std::unique_ptr<ConnectionData> data;
    // A complex key below is a pair of room name and whether its
    // state is Invited. The spec mandates to keep Invited room state
    // separately; specifically, we should keep objects for Invite and
    // Leave state of the same room if the two happen to co-exist.
    QHash<std::pair<QString, bool>, Room*> roomMap;
    /// Mapping from serverparts to alias/room id mappings,
    /// as of the last sync
    QHash<QString, QString> roomAliasMap;
    QVector<QString> roomIdsToForget;
    QVector<QString> pendingStateRoomIds;
    // It's an ordered map to make Connection::userIds() return an already sorted list
    QMap<QString, User*> userMap;
    std::unordered_map<QString, Avatar> userAvatarMap;
    DirectChatsMap directChats;
    QMultiHash<QString, QString> directChatMemberIds;
    // The below two variables track local changes between sync completions.
    // See https://github.com/quotient-im/libQuotient/wiki/Handling-direct-chat-events
    DirectChatsMap dcLocalAdditions;
    DirectChatsMap dcLocalRemovals;
    std::unordered_map<QString, EventPtr> accountData;
    QMetaObject::Connection syncLoopConnection {};
    int syncTimeout = -1;
    std::optional<rust::Box<crypto::CryptoMachine>> cryptoMachine;
    struct KeyShareRequest {
        //! The room may get deleted while the request waits in the queue
        QPointer<Room> room;
        std::function<void()> then;
        std::function<void()> onFailure;
    };
    QQueue<KeyShareRequest> keyShareQueue;
    bool keyShareRunning = false;

    GetCapabilitiesJob::Capabilities capabilities{};

    bool isInitializingBackup = false;
    bool isUploadingKeysToBackup = false;

    QVector<GetLoginFlowsJob::LoginFlow> loginFlows;

    static inline bool encryptionDefault = false;
    bool useEncryption = encryptionDefault;
    static inline bool directChatEncryptionDefault = false;
    bool encryptDirectChats = directChatEncryptionDefault;

    JobHandle<GetWellknownJob> resolverJob{};
    JobHandle<GetLoginFlowsJob> loginFlowsJob{};

    JobHandle<SyncJob> syncJob{};
    bool lastSyncSuccessful = true;
    JobHandle<LogoutJob> logoutJob{};

    bool cacheState = true;
    bool cacheToBinary =
        SettingsGroup("libQuotient"_L1).get("cache_type"_L1,
                                            SettingsGroup("libQMatrixClient"_L1).get<QString>("cache_type"_L1))
        != "json"_L1;
    bool lazyLoading = false;

    bool supportsLoginFlow(const LoginFlowType& flowType) const
    {
        return rangeContains(loginFlows, flowType, &LoginFlow::type);
    }

    bool isHandlingOutgoing = false;
    std::vector<std::shared_ptr<QPromise<bool>>> outgoingRequestsWaiters;
    //! Whether the outgoing requests loop should do another round even after a failure
    bool outgoingRerunRequested = false;
    //! Ids of RoomMessage requests posted to a room but not yet confirmed by the server
    QSet<QString> roomMessageRequestsInFlight;

    unsigned int lastScheduledRequest = 0;
    bool isBeingDestructed = false;

    //! \brief Check the homeserver and resolve it if needed, before connecting
    //!
    //! A single entry for functions that need to check whether the homeserver is valid before
    //! running. Emits resolveError() if the homeserver URL is not valid and cannot be resolved
    //! from \p userId; loginError() if the homeserver is accessible but doesn't support \p
    //! flowType.
    //!
    //! \param userId    fully-qualified MXID to resolve HS from
    //! \param flowType      optionally, a login flowType that should be supported;
    //!                  `std::nullopt`, if there are no login flowType requirements
    //! \return a future that becomes ready once the homeserver is available; if the homeserver
    //!         URL is incorrect or other problems occur, the future is never resolved and is
    //!         deleted (along with associated continuations) as soon as the problem becomes
    //!         apparent
    //! \sa resolveServer, resolveError, loginError
    QFuture<void> ensureHomeserver(const QString& userId, const LoginFlowType& flowType = {});
    template <typename... LoginArgTs>
    void loginToServer(LoginArgTs&&... loginArgs);
    void completeSetup(const QString& mxId, bool newLogin = true,
                       const std::optional<QString>& deviceId = {},
                       const std::optional<QString>& accessToken = {});
    void removeRoom(const QString& roomId);

    void consumeRoomData(SyncDataList&& roomDataList, bool fromCache);
    void consumeAccountData(Events&& accountDataEvents);
    void consumePresenceData(Events&& presenceData);
    void consumeToDeviceEvents(Events&& toDeviceEvents);

    void packAndSendAccountData(EventPtr&& event)
    {
        const auto eventType = event->matrixType();
        q->callApi<SetAccountDataJob>(data->userId(), eventType,
                                      event->contentJson());
        accountData[eventType] = std::move(event);
        emit q->accountDataChanged(eventType);
    }

    template <EventClass EventT, typename ContentT>
    void packAndSendAccountData(ContentT&& content)
    {
        packAndSendAccountData(
            makeEvent<EventT>(std::forward<ContentT>(content)));
    }
    QString topLevelStatePath() const
    {
        return q->stateCacheDir().filePath("state.json"_L1);
    }

    void saveAccessTokenToKeychain() const;
    void dropAccessToken();
    void processOutgoingRequests();

    //! \brief Send an m.key.verification.accept event to the session
    //! \param session The session to send the event to
    void acceptKeyVerification(KeyVerificationSession* session);

    //! \brief Send an m.key.verification.start event to the session
    //! This does not start a new verification session
    //! \param session The session to send the event to
    void startKeyVerification(KeyVerificationSession* session);

    //! \brief Send an m.key.verification.mac event to the session
    //! This is sent after the user confirms that the sas emoji match
    //! \param session The session to send the event to
    void confirmKeyVerification(KeyVerificationSession* session);

    void cancelKeyVerification(KeyVerificationSession* session);

    void acceptSas(KeyVerificationSession* session);

    //! \brief Query the state of a key verification session
    //! \param session The session to query the state for
    KeyVerificationSession::State keyVerificationSessionState(KeyVerificationSession* session);

    //! \brief Query the state of a sas verification
    //! \param session The session to query the state for
    KeyVerificationSession::SasState sasState(KeyVerificationSession* session);

    //! \brief Query the sas emoji of a session
    //! If the session is not in a state to show emoji, the return value
    //! \param session The session to query the emoji for
    QList<std::pair<QString, QString>> keyVerificationSasEmoji(KeyVerificationSession* session);

    void requestDeviceVerification(KeyVerificationSession* session);
    void requestUserVerification(KeyVerificationSession* session);
    void monitorVerification(KeyVerificationSession *session);
    void monitorSas(KeyVerificationSession *session);

    void initializeExistingBackup();
    //! Called when the server says that the backup being uploaded to isn't the current one
    void handleBackupVersionChange();

    void concludeSync();

    //! \brief Receive sync changes into the crypto machine, retrying locally on failure
    //!
    //! The first attempt runs synchronously; on failure, up to 2 retries follow, 0.5 s apart.
    //! \return a future that becomes ready once the crypto machine has settled with the changes
    //!         (processed successfully, or given up on)
    QFuture<void> receiveCryptoSyncChanges(const QByteArray& rawData);

    //! \brief Feed sync changes into the crypto machine, emitting the resulting signals
    void processSyncChanges(const rust::Box<crypto::SyncChanges>& syncChanges);

    QFuture<void> setupPicklingKey();
    bool setupCryptoMachine(const QByteArray& picklingKey);
    void sendRoomMessageRequest(Room* room, const QString& requestId, RoomEventPtr event);
    void runShareKey(KeyShareRequest request);
    void shareKeyWithMembers(KeyShareRequest request);
    void sendKeys(Quotient::Connection::Private::KeyShareRequest &&request,
                  rust::Vec<rust::String> ids, HistoryVisibility visibility);
    JobHandle<QueryKeysJob> startKeysQuery(const crypto::OutgoingRequest& request);
    //! \brief Run the outgoing requests loop until it stops
    //!
    //! The future yields false if a key query failed or couldn't be processed, true otherwise.
    QFuture<bool> whenOutgoingRequestsDone();
    void finishOutgoingRequestsWaiters(bool keysQueriesSucceeded);
    void startKeyShare();

    QString databaseDir() const;
};
} // namespace Quotient
