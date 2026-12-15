/*
 * Copyright 2011 Intel Corporation.
 * Copyright (C) 2013-2020 Jolla Ltd.
 * Copyright (C) 2021 Open Mobile Platform LLC.
 *
 * This program is licensed under the terms and conditions of the
 * Apache License, version 2.0.  The full text of the Apache License is at
 * http://www.apache.org/licenses/LICENSE-2.0
 */


#include <QFileInfo>

#include <qmailaccount.h>
#include <qmailstore.h>

#include "emailmessage.h"
#include "logging_p.h"
#include "emailutils.h"

#include <qmailnamespace.h>
#include <qmailcrypto.h>
#include <qmaildisconnected.h>

#include <QTextDocument>
#include <QTemporaryFile>
#include <QStandardPaths>
#include <QDir>
#include <QUrl>
#include <QtConcurrent>
#include <QFuture>
#include <QFutureWatcher>
#include <QGlobalStatic>

namespace {

struct PartFinder {
    PartFinder(const QByteArray &type, const QByteArray &subType, const QMailMessagePart *&part)
        : type(type), subType(subType), partFound(part) {}

    QByteArray type;
    QByteArray subType;
    const QMailMessagePart *&partFound;

    bool operator()(const QMailMessagePart &part) {
        if (part.contentType().matches(type, subType)) {
            partFound = const_cast<QMailMessagePart*>(&part);
            return false;
        }
        return true;
    }
};

// Supported image types by webkit
const QStringList supportedImageTypes = (QStringList()
                                         <<  "jpeg" << "jpg" << "png" << "gif" << "bmp" << "ico" << "webp");

// Cache transient memory changes, like for encrypted messages.
typedef QHash<QMailMessageId, QSharedPointer<QMailMessage>> MemoryMessageHash;
Q_GLOBAL_STATIC(MemoryMessageHash, cachedMemoryMessages)
}

EmailMessage::EmailMessage(QObject *parent)
    : QObject(parent)
    , m_account(QMailAccountId())
    , m_id(QMailMessageId())
    , m_originalMessageId(QMailMessageId())
    , m_idToRemove(QMailMessageId())
    , m_newMessage(true)
    , m_requestReadReceipt(false)
    , m_downloadActionId(0)
    , m_htmlBodyConstructed(false)
    , m_calendarStatus(Unknown)
    , m_autoVerifySignature(false)
    , m_signatureStatus(NoDigitalSignature)
    , m_encryptionStatus(NoDigitalEncryption)
{
    setPriority(NormalPriority);
}

EmailMessage::~EmailMessage()
{
    if (m_decryptedMessage) {
        // Policy: the decrypted message is kept in cache as long
        // as the message that triggered the decryption is alive.
        // Like that, replying to or forwarding the message uses the
        // decrypted version.
        cachedMemoryMessages->remove(m_id);
    }
}

// ############ Slots ###############
void EmailMessage::onMessagesDownloaded(const QMailMessageIdList &ids, bool success)
{
    for (const QMailMessageId &id : ids) {
        if (id == m_id) {
            disconnect(EmailAgent::instance(), &EmailAgent::messagesDownloaded,
                       this, &EmailMessage::onMessagesDownloaded);
            if (success) {
                // Reload the message
                m_msg = QMailMessage(m_id);
                m_bodyText = EmailAgent::instance()->bodyPlainText(m_msg);
                emitMessageReloadedSignals();
                emit messageDownloaded();
            } else {
                emit messageDownloadFailed();
            }
            return;
        }
    }
}

void EmailMessage::onMessagePartDownloaded(const QMailMessageId &messageId, const QString &partLocation, bool success)
{
    if (messageId == m_id) {
        // Reload the message
        m_msg = QMailMessage(m_id);
        QMailMessagePartContainer *plainTextcontainer = m_msg.findPlainTextContainer();
        // // Check if is the html text part first
        if (QMailMessagePartContainer *container = m_msg.findHtmlContainer()) {
            QMailMessagePart::Location location = static_cast<const QMailMessagePart *>(container)->location();
            if (location.toString(true) == partLocation) {
                disconnect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
                           this, &EmailMessage::onMessagePartDownloaded);
                if (success) {
                    emit htmlBodyChanged();
                    // If plain text body is not present we also refresh quotedBody here
                    if (!plainTextcontainer) {
                        emit quotedBodyChanged();
                    }
                }
                return;
            }
        }
        // Check if is the plain text part
        if (plainTextcontainer) {
            QMailMessagePart::Location location = static_cast<const QMailMessagePart *>(plainTextcontainer)->location();
            if (location.toString(true) == partLocation) {
                m_bodyText = EmailAgent::instance()->bodyPlainText(m_msg);
                disconnect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
                           this, &EmailMessage::onMessagePartDownloaded);
                if (success) {
                    emit bodyChanged();
                    emit quotedBodyChanged();
                }
                return;
            }
        }
        // Check if is the calendar invitation part
        if (const QMailMessagePart *calendarPart = getCalendarPart()) {
            QMailMessagePart::Location location = calendarPart->location();
            if (location.toString(true) == partLocation) {
                disconnect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
                           this, &EmailMessage::onMessagePartDownloaded);
                if (success) {
                    m_calendarStatus = Downloaded;
                    saveTempCalendarInvitation(*calendarPart);
                } else {
                    m_calendarStatus = Failed;
                    qCWarning(lcEmail) << Q_FUNC_INFO << "Failed to download calendar invitation part";
                }
                emit calendarInvitationStatusChanged();
                return;
            }
        }
    }
}

void EmailMessage::onInlinePartDownloaded(const QMailMessageId &messageId, const QString &partLocation, bool success)
{
    if (messageId == m_id) {
        if (success) {
            // Reload the message and insert the image
            m_msg = QMailMessage(m_id);
            QMailMessagePart &part = m_msg.partAt(m_partsToDownload.value(partLocation));
            insertInlineImage(part);
        } else {
            // remove the image placeholder if the content fails to download
            QMailMessagePart &part = m_msg.partAt(m_partsToDownload.value(partLocation));
            removeInlineImagePlaceholder(part);
        }
        emit htmlBodyChanged();
        m_partsToDownload.remove(partLocation);
        if (m_partsToDownload.isEmpty()) {
            emit inlinePartsDownloaded();
            disconnect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
                       this, &EmailMessage::onInlinePartDownloaded);
        }
    }
}

void EmailMessage::onSendCompleted(bool success)
{
    emit sendCompleted(success);
}

// ############# Invokable API ########################
void EmailMessage::cancelMessageDownload()
{
    if (m_downloadActionId) {
        EmailAgent::instance()->cancelAction(m_downloadActionId);
        disconnect(EmailAgent::instance(), &EmailAgent::messagesDownloaded,
                   this, &EmailMessage::onMessagesDownloaded);
        disconnect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
                   this, &EmailMessage::onMessagePartDownloaded);
    }
}

void EmailMessage::downloadMessage()
{
    requestMessageDownload();
}

void EmailMessage::cancelAttachmentDownload(const QString &location)
{
    EmailAgent::instance()->cancelAttachmentDownload(location);
}

bool EmailMessage::downloadAttachment(const QString &location)
{
    return m_id.isValid() ? EmailAgent::instance()->downloadAttachment(&m_msg, location) : false;
}

void EmailMessage::getCalendarInvitation()
{
    // Reload the message, because downloaded attachments might change parts location
    // and this info should be updated before attempt of retrieving of the calendar part.
    m_msg = QMailMessage(m_id);
    if (const QMailMessagePart *calendarPart = getCalendarPart()) {
        if (calendarPart->contentAvailable()) {
            saveTempCalendarInvitation(*calendarPart);
        } else {
            qCDebug(lcEmail) << "Calendar invitation content not available yet, downloading";
            m_calendarStatus = Downloading;
            emit calendarInvitationStatusChanged();
            if (m_msg.multipartType() == QMailMessage::MultipartNone) {
                requestMessageDownload();
            } else {
                requestMessagePartDownload(calendarPart);
            }
        }
    } else {
        m_calendarInvitationUrl = QString();
        emit calendarInvitationUrlChanged();
        qCWarning(lcEmail) << Q_FUNC_INFO <<  "The message does not contain a calendar invitation";
   }
}

typedef QPair<QSharedPointer<QMailMessage>, QMailCrypto::SignatureResult> ThreadedSignedMessage;

static ThreadedSignedMessage signatureHelper(QMailMessage *msg,
                                              const QString &engine,
                                              const QStringList &keys)
{
    // Encapsulate msg pointer into a QSharedPointer to ensure
    // that it will be deleted when not needed anymore.
    return ThreadedSignedMessage(QSharedPointer<QMailMessage>(msg),
                                 QMailCryptographicService::sign(msg, engine, keys));
}

void EmailMessage::loadFromFile(const QString &path)
{
    cancelMessageDownload();
    m_msg = QMailMessage::fromRfc2822File(path);
    m_msg.setStatus(QMailMessage::ContentAvailable, true);
    m_msg.setStatus(QMailMessage::Temporary, true);
    if (contentType() == EmailMessage::HTML)
        emit htmlBodyChanged();
    else
        setBody(m_msg.body().data());
    emit dateChanged();
    emit fromChanged();
    emit subjectChanged();
    emit toChanged();
    emit priorityChanged();
    emit storedMessageChanged();
}

void EmailMessage::send()
{
    // Check if we are about to send a existent draft message
    // if so create a new message with the draft content
    if (m_msg.id().isValid()) {
        QMailMessage newMessage;
        EmailMessage::Priority previousMessagePriority = this->priority();

        // Record any message properties we should retain
        newMessage.setResponseType(m_msg.responseType());
        newMessage.setParentAccountId(m_account.id());
        newMessage.setFrom(m_msg.from());
        if (!m_originalMessageId.isValid() && m_msg.inResponseTo().isValid()) {
            m_originalMessageId = m_msg.inResponseTo();
            if (newMessage.responseType() == QMailMessage::UnspecifiedResponse ||
                    newMessage.responseType() == QMailMessage::NoResponse) {
                newMessage.setResponseType(QMailMessage::Reply);
            }
        }
        // Copy all headers
        for (const QMailMessageHeaderField &headerField : m_msg.headerFields()) {
            newMessage.appendHeaderField(headerField);
        }
        m_msg = newMessage;
        this->setPriority(previousMessagePriority);
        m_idToRemove = m_id;
        m_id = QMailMessageId();
    }

    buildMessage(&m_msg);

    // We may delay sending after asynchronous actions
    // have been done, otherwise, we send immediately.
    if (!m_signingKeys.isEmpty() && !m_signingPlugin.isEmpty()) {
        // Ensure that the CryptographicService object
        // is created in the main thread.
        QMailCryptographicService::instance();

        // Execute signature in a thread, using a copy of the message.
        QMailMessage *signedCopy = new QMailMessage(m_msg);
        QFutureWatcher<ThreadedSignedMessage> *signingWatcher
            = new QFutureWatcher<ThreadedSignedMessage>(this);
        connect(signingWatcher,
                &QFutureWatcher<ThreadedSignedMessage>::finished,
                this,
                [=] {
                    signingWatcher->deleteLater();
                    m_msg = *signingWatcher->result().first;
                    onSignCompleted(signingWatcher->result().second);
                });
        QFuture<ThreadedSignedMessage> future
            = QtConcurrent::run(signatureHelper, signedCopy,
                                m_signingPlugin, m_signingKeys);
        signingWatcher->setFuture(future);
    } else {
        sendBuiltMessage();
    }
}

void EmailMessage::sendBuiltMessage()
{
    bool stored = false;

    // Message present only on the local device until we externalise or send it
    m_msg.setStatus(QMailMessage::LocalOnly, true);
    stored = QMailStore::instance()->addMessage(&m_msg);

    EmailAgent *emailAgent = EmailAgent::instance();
    if (stored) {
        connect(emailAgent, &EmailAgent::sendCompleted, this, &EmailMessage::onSendCompleted);
        emailAgent->sendMessage(m_msg.id());
        if (m_idToRemove.isValid()) {
            emailAgent->expungeMessages(QMailMessageIdList() << m_idToRemove);
            m_idToRemove = QMailMessageId();
        }
        // Send messages are always new at this point
        m_newMessage = false;
        emitSignals();

        if (m_msg.inResponseTo().isValid()) {
            const QString description = QString::fromLatin1("Marking message as replied/forwared");
            switch (m_msg.responseType()) {
            case (QMailMessage::Reply):
                QMailDisconnected::flagMessage(m_msg.inResponseTo(),
                                               QMailMessage::Replied, 0, description);
                break;
            case (QMailMessage::ReplyToAll):
                QMailDisconnected::flagMessage(m_msg.inResponseTo(),
                                               QMailMessage::RepliedAll, 0, description);
                break;
            case (QMailMessage::Forward):
            case (QMailMessage::ForwardPart):
                QMailDisconnected::flagMessage(m_msg.inResponseTo(),
                                               QMailMessage::Forwarded, 0, description);
                break;
            default:
                break;
            }
        }
    } else {
       qCWarning(lcEmail) << "Error: queuing message, stored:" << stored;
    }

    emit sendEnqueued(stored);
}

void EmailMessage::onSignCompleted(QMailCrypto::SignatureResult result)
{
    if (result != QMailCrypto::SignatureValid) {
        qCWarning(lcEmail) << "Error: cannot sign message, SignatureResult: " << result;
        setSignatureStatus(EmailMessage::SignedInvalid);

        emit sendEnqueued(false);
    } else {
        setSignatureStatus(EmailMessage::SignedValid);

        sendBuiltMessage();
    }
}

bool EmailMessage::sendReadReceipt(const QString &subjectPrefix, const QString &readReceiptBodyText)
{
    if (!m_msg.id().isValid()) {
        qCWarning(lcEmail) << "cannot send read receipt for invalid message";
        return false;
    }
    if (!requestReadReceipt()) {
        return false;
    }
    QMailMessage outgoingMessage = QMailMessage::asReadReceipt(m_msg, readReceiptBodyText,
                                                               subjectPrefix, QStringLiteral("sailfishos.org; Email application"));
    outgoingMessage.setFrom(QMailAddress(recipientAddress()));

    // set message basic attributes
    outgoingMessage.setStatus(QMailMessage::Outgoing, true);
    outgoingMessage.setStatus(QMailMessage::ContentAvailable, true);
    outgoingMessage.setStatus(QMailMessage::PartialContentAvailable, true);
    outgoingMessage.setStatus(QMailMessage::Read, true);
    outgoingMessage.setStatus((QMailMessage::Outbox | QMailMessage::Draft), true);

    outgoingMessage.setParentFolderId(QMailFolderId::LocalStorageFolderId);

    outgoingMessage.setSize(m_msg.indicativeSize() * 1024);

    // Message present only on the local device until we externalise or send it
    outgoingMessage.setStatus(QMailMessage::LocalOnly, true);

    if (QMailStore::instance()->addMessage(&outgoingMessage)) {
        EmailAgent *emailAgent = EmailAgent::instance();
        emailAgent->sendMessage(outgoingMessage.id());
        emailAgent->expungeMessages(QMailMessageIdList() << outgoingMessage.id());
    } else {
        qCWarning(lcEmail) << "Failed to add read receipt email into mail storage";
        return false;
    }
    return true;
}

void EmailMessage::saveDraft()
{
    buildMessage(&m_msg);

    QMailAccount account(m_msg.parentAccountId());
    QMailFolderId draftFolderId = account.standardFolder(QMailFolder::DraftsFolder);

    if (draftFolderId.isValid()) {
        m_msg.setParentFolderId(draftFolderId);
    } else {
        //local storage set on buildMessage step
        qCWarning(lcEmail) << "Drafts folder not found, saving to local storage!";
    }

    bool saved = false;

    // Unset outgoing and outbox so it wont really send
    // when we sync to the server Drafts folder
    m_msg.setStatus(QMailMessage::Outgoing, false);
    m_msg.setStatus(QMailMessage::Outbox, false);
    m_msg.setStatus(QMailMessage::Draft, true);
    // This message is present only on the local device until we externalise or send it
    m_msg.setStatus(QMailMessage::LocalOnly, true);

    if (!m_msg.id().isValid()) {
        saved = QMailStore::instance()->addMessage(&m_msg);
    } else {
        saved = QMailStore::instance()->updateMessage(&m_msg);
        m_newMessage = false;
    }
    // Sync to the server, so the message will be in the remote Drafts folder
    if (saved) {
        QMailDisconnected::flagMessage(m_msg.id(), QMailMessage::Draft, QMailMessage::Temporary,
                                       "Flagging message as draft");
        QMailDisconnected::moveToFolder(QMailMessageIdList() << m_msg.id(), m_msg.parentFolderId());
        EmailAgent::instance()->exportUpdates(QMailAccountIdList() << m_msg.parentAccountId());
        emitSignals();
    } else {
        qCWarning(lcEmail) << "Failed to save message!";
    }
}

QStringList EmailMessage::attachments()
{
    if (m_id.isValid() && m_msg.isEncrypted()) {
        // Treat the encrypted part as an attachment to allow external treatment.
        m_attachments.clear();
        m_attachments << m_msg.partAt(1).displayName();
    } else if (m_id.isValid()) {
        if (!(m_msg.status() & QMailMessageMetaData::HasAttachments))
            return QStringList();

        m_attachments.clear();
        for (const QMailMessagePart::Location &location : m_msg.findAttachmentLocations()) {
            const QMailMessagePart &attachmentPart = m_msg.partAt(location);
            m_attachments << attachmentPart.displayName();
        }
    }

    return m_attachments;
}

QStringList EmailMessage::attachmentLocations() const
{
    QStringList locations;

    if (m_id.isValid() && m_msg.isEncrypted()) {
        // Treat the encrypted part as an attachment to allow external treatment.
        locations << m_msg.partAt(1).location().toString(true);
    } else if (m_id.isValid() && (m_msg.status() & QMailMessageMetaData::HasAttachments)) {
        for (const QMailMessagePart::Location &location : m_msg.findAttachmentLocations()) {
            locations << location.toString(true);
        }
    }

    return locations;
}

AttachmentListModel::Attachment EmailMessage::attachment(const QString &location) const
{
    AttachmentListModel::Attachment attachment;
    QMailMessagePartContainer::Location partLocation(location);

    if (m_id.isValid() && m_msg.contains(partLocation)) {
        QString path;
        QMailMessagePart part = m_msg.partAt(partLocation);
        attachment.location = location;
        attachment.displayName = attachmentName(part);
        attachment.downloaded = attachmentPartDownloaded(part);
        attachment.mimeType = QString::fromLatin1(part.contentType().content());
        attachment.size = attachmentSize(part);
        attachment.title = attachmentTitle(part);
        attachment.type = (isEmailPart(part)) ? AttachmentListModel::Email : AttachmentListModel::Other;
        if (!m_msg.id().isValid()) {
            // Memory only message.
            attachment.status = EmailAgent::Downloaded;
            attachment.progressInfo = 1.;
            attachment.url = QStringLiteral("message://%1/%2").arg(m_id.toULongLong()).arg(location);
        } else {
            attachment.status = EmailAgent::instance()->attachmentDownloadStatus(m_msg, location, &path);
            if (!path.isEmpty()) {
                attachment.url = QUrl::fromLocalFile(path).toString();
            }
            attachment.progressInfo = EmailAgent::instance()->attachmentDownloadProgress(location);
        }
    }

    return attachment;
}

AttachmentListModel* EmailMessage::attachmentModel()
{
    if (!m_attachmentModel) {
        m_attachmentModel = new AttachmentListModel(this);
    }
    return m_attachmentModel;
}

int EmailMessage::accountId() const
{
    return m_msg.parentAccountId().toULongLong();
}

// Email address of the account having the message
QString EmailMessage::accountAddress() const
{
    QMailAccount account(m_msg.parentAccountId());
    return account.fromAddress().address();
}

// Email address the message was sent to
QString EmailMessage::recipientAddress() const
{
    const QMailAccount account(m_msg.parentAccountId());
    const QMailAddress aliases(account.fromAliases());
    if (!aliases.isNull()) {
        // Try to match one of the group address with the
        // to: and cc: fields of the message.
        QSet<QString> recipients;
        for (const QMailAddress &add : m_msg.to()) {
            recipients.insert(add.address());
        }
        for (const QMailAddress &add : m_msg.cc()) {
            recipients.insert(add.address());
        }
        if (aliases.isGroup()) {
            for (const QMailAddress &sub : aliases.groupMembers()) {
                if (recipients.contains(sub.address())) {
                    return sub.address();
                }
            }
        } else {
            if (recipients.contains(aliases.address())) {
                return aliases.address();
            }
        }
    }
    return account.fromAddress().address();
}

int EmailMessage::folderId() const
{
    return m_msg.parentFolderId().toULongLong();
}

QStringList EmailMessage::bcc() const
{
    return QMailAddress::toStringList(m_msg.bcc());
}

QString EmailMessage::body()
{
    if (QMailMessagePartContainer *container = m_msg.findPlainTextContainer()) {
        if (container->contentAvailable()) {
            if (m_bodyText.length()) {
                return m_bodyText;
            } else {
                return QStringLiteral(" ");
            }
        } else {
            if (m_msg.multipartType() == QMailMessage::MultipartNone) {
                requestMessageDownload();
            } else {
                requestMessagePartDownload(container);
            }
            return QString();
        }
    }

    // Fallback to body text when message does not have container. E.g. when
    // we're composing an email message.
    return m_bodyText;
}

QString EmailMessage::calendarInvitationUrl()
{
    return m_calendarInvitationUrl;
}

bool EmailMessage::hasCalendarInvitation() const
{
    return (m_msg.status() & QMailMessageMetaData::CalendarInvitation) != 0;
}

bool EmailMessage::hasCalendarCancellation() const
{
    return (m_msg.status() & QMailMessageMetaData::CalendarCancellation) != 0;
}

EmailMessage::AttachedDataStatus EmailMessage::calendarInvitationStatus() const
{
    return m_calendarStatus;
}

QString EmailMessage::calendarInvitationBody() const
{
    const QMailMessagePart *calendarPart = getCalendarPart();
    return (calendarPart && calendarPart->contentAvailable())
            ? calendarPart->body().data() : QString();
}

bool EmailMessage::calendarInvitationSupportsEmailResponses() const
{
    if (!hasCalendarInvitation()) {
        return false;
    }

    // Exchange ActiveSync: Checking Message Class
    if (m_msg.customField("X-EAS-MESSAGE-CLASS").compare("IPM.Schedule.Meeting.Request") == 0) {
        return true; // Exchange ActiveSync invitations support response by email
    }

    // Add other account types here when those support response by email
    return false;
}

QStringList EmailMessage::cc() const
{
    return QMailAddress::toStringList(m_msg.cc());
}

EmailMessage::ContentType EmailMessage::contentType() const
{
    // Treat only "text/plain" and invalid message as Plain and others as HTML.
    if (m_id.isValid() || m_msg.contentAvailable()) {
        if (m_msg.findHtmlContainer()
            || (m_msg.multipartType() == QMailMessagePartContainer::MultipartNone
                && m_msg.contentDisposition().type() == QMailMessageContentDisposition::Inline
                && m_msg.contentType().matches("image")
                && supportedImageTypes.contains(m_msg.contentType().subType().toLower()))) {
            return EmailMessage::HTML;
        } else {
            return EmailMessage::Plain;
        }
    }
    return EmailMessage::HTML;
}

bool EmailMessage::autoVerifySignature() const
{
    return m_autoVerifySignature;
}

EmailMessage::SignatureStatus EmailMessage::signatureStatus() const
{
    return m_signatureStatus;
}

EmailMessage::EncryptionStatus EmailMessage::encryptionStatus() const
{
    return m_encryptionStatus;
}

QDateTime EmailMessage::date() const
{
    return m_msg.date().toLocalTime();
}

QString EmailMessage::from() const
{
    return m_msg.from().toString();
}

QString EmailMessage::fromAddress() const
{
    return m_msg.from().address();
}

QString EmailMessage::fromDisplayName() const
{
    return m_msg.from().name();
}

QString EmailMessage::htmlBody()
{
    if (m_htmlBodyConstructed) {
        return m_htmlText;
    }

    // Fallback to plain message if no html body.
    QMailMessagePartContainer *container = m_msg.findHtmlContainer();
    if (contentType() == EmailMessage::HTML && container) {
        if (container->contentAvailable()) {
            // Some email clients don't add html tags to the html
            // body in case there's no content in the email body itself
            if (container->body().data().length()) {
                m_htmlText = container->body().data();
                // Check if we have some inline parts
                QList<QMailMessagePart::Location> inlineParts = m_msg.findInlinePartLocations();
                if (!inlineParts.isEmpty()) {
                    // Check if we have something downloading already
                    if (m_partsToDownload.isEmpty()) {
                        insertInlineImages(inlineParts);
                    }
                }
            } else {
                m_htmlText = QStringLiteral("<br/>");
            }
            m_htmlBodyConstructed = true;
            return m_htmlText;
        } else {
            if (m_msg.multipartType() == QMailMessage::MultipartNone) {
                requestMessageDownload();
            } else {
                requestMessagePartDownload(container);
            }
            return QString();
        }
    } else if (contentType() == EmailMessage::HTML) {
        // Case with an in-line image.
        // Create a fake HTML body to display the content inline.
        if (m_msg.contentAvailable()) {
            QString bodyData;
            if (m_msg.body().transferEncoding() == QMailMessageBody::Base64) {
                bodyData = QString::fromLatin1(m_msg.body().data(QMailMessageBody::Encoded));
            } else {
                bodyData = QString::fromLatin1(m_msg.body().data(QMailMessageBody::Decoded).toBase64());
            }
            m_htmlText
                    = QString::fromLocal8Bit("<html><body><img src=\"data:%1;base64,%2\" nemo-inline-image-loading=\"no\" /></body></html>")
                    .arg(m_msg.contentDisposition().filename(), bodyData);
            m_htmlBodyConstructed = true;
            return m_htmlText;
        } else {
            requestMessageDownload();
        }
        return QString();
    }

    return body();
}

QString EmailMessage::inReplyTo() const
{
    return m_msg.inReplyTo();
}

QString EmailMessage::signingPlugin() const
{
    return m_signingPlugin;
}

QStringList EmailMessage::signingKeys() const
{
    return m_signingKeys;
}

int EmailMessage::messageId() const
{
    return m_id.toULongLong();
}

bool EmailMessage::multipleRecipients() const
{
    QStringList recipients = this->recipients();

    if (!recipients.size()) {
        return false;
    } else if (recipients.size() > 1) {
        return true;
    } else if (!recipients.contains(this->accountAddress(), Qt::CaseInsensitive)
               && !recipients.contains(this->replyTo(), Qt::CaseInsensitive)) {
        return true;
    }

    return false;
}

int EmailMessage::numberOfAttachments() const
{
    if (m_msg.isEncrypted()) {
        // Allow to download the encrypted part for external treatment.
        return 1;
    } else if (!(m_msg.status() & QMailMessageMetaData::HasAttachments)) {
        return 0;
    }

    const QList<QMailMessagePart::Location> &attachmentLocations = m_msg.findAttachmentLocations();
    return attachmentLocations.count();
}

int EmailMessage::originalMessageId() const
{
    return m_originalMessageId.toULongLong();
}

QString EmailMessage::preview() const
{
    return m_msg.preview();
}

EmailMessage::Priority EmailMessage::priority() const
{
    if (m_msg.status() & QMailMessage::HighPriority) {
        return HighPriority;
    } else if (m_msg.status() & QMailMessage::LowPriority) {
        return LowPriority;
    }

    return NormalPriority;
}

QString EmailMessage::quotedBody()
{
    QString qBody;
    QMailMessagePartContainer *container = m_msg.findPlainTextContainer();
    if (container) {
        qBody = body();
    } else {
        // If plain text body is not available we extract the text from the html part
        QTextDocument doc;
        doc.setHtml(htmlBody());
        qBody = doc.toPlainText();
    }

    qBody.prepend('\n');
    qBody.replace('\n', "\n> ");
    qBody.truncate(qBody.size() - 1);  // remove the extra ">" put there by QString.replace
    return qBody;
}

QStringList EmailMessage::recipients() const
{
    QStringList recipients;
    QList<QMailAddress> addresses = m_msg.recipients();
    for (const QMailAddress &address : addresses) {
        recipients << address.address();
    }
    return recipients;
}

QStringList EmailMessage::recipientsDisplayName() const
{
    QStringList recipients;
    QList<QMailAddress> addresses = m_msg.recipients();
    for (const QMailAddress &address : addresses) {
        if (address.name().isEmpty()) {
            recipients << address.address();
        } else {
            recipients << address.name();
        }
    }
    return recipients;
}

bool EmailMessage::read() const
{
    return (m_msg.status() & QMailMessage::Read);
}

QString EmailMessage::replyTo() const
{
    return m_msg.replyTo().address();
}

EmailMessage::ResponseType EmailMessage::responseType() const
{
    switch (m_msg.responseType()) {
    case QMailMessage::NoResponse:
        return NoResponse;
    case QMailMessage::Reply:
        return Reply;
    case QMailMessage::ReplyToAll:
        return ReplyToAll;
    case QMailMessage::Forward:
        return Forward;
    case QMailMessage::ForwardPart:
        return ForwardPart;
    case QMailMessage::Redirect:
        return Redirect;
    case QMailMessage::UnspecifiedResponse:
    default:
        return UnspecifiedResponse;
    }
}

bool EmailMessage::requestReadReceipt() const
{
    return m_requestReadReceipt;
}

void EmailMessage::setAttachments(const QStringList &uris)
{
    // Signals are only emited when message is constructed
    m_attachments = uris;
}

void EmailMessage::setBcc(const QStringList &bccList)
{
    if (bccList.size() || bcc().size()) {
        m_msg.setBcc(QMailAddress::fromStringList(bccList));
        emit bccChanged();
        emit multipleRecipientsChanged();
    }
}

void EmailMessage::setBody(const QString &body)
{
    if (m_bodyText != body) {
        m_bodyText = body;
        emit bodyChanged();
    }
}

void EmailMessage::setCc(const QStringList &ccList)
{
    if (ccList.size() || cc().size()) {
        m_msg.setCc(QMailAddress::fromStringList(ccList));
        emit ccChanged();
        emit multipleRecipientsChanged();
    }
}

static QMailAddress matchingAddress(const QMailAddress &address, const QString &value)
{
    if (address.isGroup()) {
        for (const QMailAddress &sub : address.groupMembers()) {
            if (!matchingAddress(sub, value).isNull())
                return sub;
        }
        return QMailAddress();
    }
    return (address.isNull()
            || address.address() == value
            || address.name() == value
            || address.toString() == value) ? address : QMailAddress();
}

void EmailMessage::setFrom(const QString &sender)
{
    if (!sender.isEmpty()) {
        QMailAccountIdList accountIds = QMailStore::instance()->queryAccounts(QMailAccountKey::messageType(QMailMessage::Email)
                                                                              & QMailAccountKey::status(QMailAccount::Enabled)
                                                                              , QMailAccountSortKey::name());
        bool found = false;
        // look up the account id for the given sender
        for (const QMailAccountId &id : accountIds) {
            const QMailAccount account(id);
            QMailAddress from = matchingAddress(account.fromAddress(), sender);
            if (from.isNull())
                from = matchingAddress(account.fromAliases(), sender);
            if (!from.isNull()) {
                m_account = account;
                m_msg.setParentAccountId(id);
                m_msg.setFrom(from);
                found = true;
                break;
            }
        }
        if (found) {
            emit fromChanged();
            emit accountIdChanged();
            emit accountAddressChanged();
        } else {
            qCWarning(lcEmail) << Q_FUNC_INFO << "Can't find a matching 'From' address for" << sender;
        }
    } else {
        qCWarning(lcEmail) << Q_FUNC_INFO << "Can't set a empty 'From' address.";
    }
}

void EmailMessage::setInReplyTo(const QString &messageId)
{
    if (!messageId.isEmpty()) {
        m_msg.setInReplyTo(messageId);
        emit inReplyToChanged();
    } else {
        qCWarning(lcEmail) << Q_FUNC_INFO << "Can't set a empty messageId as 'InReplyTo' header.";
    }
}

void EmailMessage::setSigningPlugin(const QString &cryptoType)
{
    if (cryptoType == m_signingPlugin)
        return;

    m_signingPlugin = cryptoType;
    emit signingPluginChanged();
}

void EmailMessage::setSigningKeys(const QStringList &fingerPrints)
{
    if (fingerPrints == m_signingKeys)
        return;

    m_signingKeys = fingerPrints;
    emit signingKeysChanged();
}

void EmailMessage::setMessageId(int messageId)
{
    QMailMessageId msgId(messageId);
    if (msgId != m_id) {
        if (msgId.isValid()) {
            m_id = msgId;
            m_msg = QMailMessage(msgId);
            if (m_msg.isEncrypted()) {
                // Look if we have a decrypted version in cache.
                QSharedPointer<QMailMessage> cached = cachedMemoryMessages->value(m_id);
                if (cached) {
                    m_msg = *cached;
                }
            }
        } else {
            m_id = QMailMessageId();
            m_msg = QMailMessage();
            qCWarning(lcEmail) << "Invalid message id" << msgId.toULongLong();
        }
        // Construct initial plain text body, even if not entirely available.
        m_bodyText = EmailAgent::instance()->bodyPlainText(m_msg);
        m_htmlBodyConstructed = false;
        m_partsToDownload.clear();

        m_requestReadReceipt = !m_msg.readReceiptRequestAddress().isNull();

        // Message loaded from the store (or a empty message), all properties changes
        emitMessageReloadedSignals();
    }
}

void EmailMessage::setOriginalMessageId(int messageId)
{
    m_originalMessageId = QMailMessageId(messageId);
    emit originalMessageIdChanged();
}

void EmailMessage::setPriority(EmailMessage::Priority priority)
{
    switch (priority) {
    case HighPriority:
        m_msg.setHeaderField("X-Priority", "1");
        m_msg.setHeaderField("Importance", "high");
        m_msg.setStatus(QMailMessage::LowPriority, false);
        m_msg.setStatus(QMailMessage::HighPriority, true);
        break;
    case LowPriority:
        m_msg.setHeaderField("X-Priority", "5");
        m_msg.setHeaderField("Importance", "low");
        m_msg.setStatus(QMailMessage::HighPriority, false);
        m_msg.setStatus(QMailMessage::LowPriority, true);
        break;
    case NormalPriority:
    default:
        m_msg.setHeaderField("X-Priority", "3");
        m_msg.removeHeaderField("Importance");
        m_msg.setStatus(QMailMessage::HighPriority, false);
        m_msg.setStatus(QMailMessage::LowPriority, false);
        break;
    }
    emit priorityChanged();
}

void EmailMessage::setRead(bool read)
{
    if (read != this->read()) {
        if (read) {
            EmailAgent::instance()->markMessageAsRead(m_id.toULongLong());
        } else {
            EmailAgent::instance()->markMessageAsUnread(m_id.toULongLong());
        }
        m_msg.setStatus(QMailMessage::Read, read);
        emit readChanged();
    }
}

void EmailMessage::setReplyTo(const QString &address)
{
    if (!address.isEmpty()) {
        QMailAddress addr(address);
        m_msg.setReplyTo(addr);
        emit replyToChanged();
    } else {
        qCWarning(lcEmail) << Q_FUNC_INFO << "Can't set a empty address as 'ReplyTo' header.";
    }
}

void EmailMessage::setResponseType(EmailMessage::ResponseType responseType)
{
    switch (responseType) {
    case NoResponse:
        m_msg.setResponseType(QMailMessage::NoResponse);
        break;
    case Reply:
        m_msg.setResponseType(QMailMessage::Reply);
        break;
    case ReplyToAll:
        m_msg.setResponseType(QMailMessage::ReplyToAll);
        break;
    case Forward:
        m_msg.setResponseType(QMailMessage::Forward);
        break;
    case ForwardPart:
        m_msg.setResponseType(QMailMessage::ForwardPart);
        break;
    case Redirect:
        m_msg.setResponseType(QMailMessage::Redirect);
        break;
    case UnspecifiedResponse:
    default:
        m_msg.setResponseType(QMailMessage::UnspecifiedResponse);
        break;
    }
    emit responseTypeChanged();
}

void EmailMessage::setRequestReadReceipt(bool requestReadRecipient)
{
    if (requestReadRecipient != m_requestReadReceipt) {
        m_requestReadReceipt = requestReadRecipient;
        emit requestReadReceiptChanged();
    }
}

void EmailMessage::setSubject(const QString &subject)
{
    m_msg.setSubject(subject);
    emit subjectChanged();
}

void EmailMessage::setTo(const QStringList &toList)
{
    if (toList.size() || to().size()) {
        m_msg.setTo(QMailAddress::fromStringList(toList));
        emit toChanged();
    }
}

void EmailMessage::setAutoVerifySignature(bool autoVerify)
{
    if (autoVerify != m_autoVerifySignature) {
        m_autoVerifySignature = autoVerify;
        emit autoVerifySignatureChanged();

        if (m_autoVerifySignature
            && m_signatureStatus == EmailMessage::SignedUnchecked) {
            verifySignature();
        }
    }
}

void EmailMessage::setSignatureStatus(SignatureStatus status)
{
    if (status != m_signatureStatus) {
        m_signatureStatus = status;
        emit signatureStatusChanged();
    }
}

void EmailMessage::setEncryptionStatus(EncryptionStatus status)
{
    if (status != m_encryptionStatus) {
        m_encryptionStatus = status;
        emit encryptionStatusChanged();
    }
}

int EmailMessage::size()
{
    return m_msg.size();
}

QString EmailMessage::subject()
{
    return m_msg.subject();
}

QStringList EmailMessage::to() const
{
    return QMailAddress::toStringList(m_msg.to());
}

// ############## Private API #########################
void EmailMessage::buildMessage(QMailMessage *msg)
{
    if (msg->responseType() == QMailMessage::Reply
        || msg->responseType() == QMailMessage::ReplyToAll
        || msg->responseType() == QMailMessage::Forward) {
        // Needed for conversations support
        if (m_originalMessageId.isValid()) {
            const QMailMessage originalMessage(m_originalMessageId);
            m_msg.setReplyReferences(originalMessage);
        }
    }

    QMailMessageContentType type("text/plain; charset=UTF-8");
    // Sending only supports plain text at the moment
    /*
    if (contentType() == EmailMessage::Plain)
        type.setSubType("plain");
    else
        type.setSubType("html");
    */
    // This should be improved to use QuotedPrintable when appending parts and inline references are implemented
    msg->setBody(QMailMessageBody::fromData(m_bodyText, type, QMailMessageBody::Base64));

    // Include attachments into the message
    if (m_attachments.size()) {
        // Attachments by file
        QStringList attachments;
        // Attachments by message part
        QList<QMailMessagePart> messageParts;
        QList<const QMailMessagePart *> messagePartPointers;
        QList<QSharedPointer<QMailMessage>> memoryMessages;

        for (QString attachment : m_attachments) {
            // Attaching referenced emails
            if (attachment.startsWith("id://")) {
                QMailMessageId msgId(attachment.midRef(5).toULongLong());
                if (!msgId.isValid()) {
                    qCWarning(lcEmail) << "Invalid message id on attachment:" << msgId << "Can not add attachment";
                    continue;
                }

                QMailMessage msg(msgId);
                auto content = msg.toRfc2822();
                auto filename = QMailMessageContentDisposition::encodeParameter(QString(msg.subject()).append(".eml"), "UTF-8");

                QMailMessageContentType contentType("message/rfc822");

                QMailMessageContentDisposition disposition(QMailMessageContentDisposition::Attachment);
                disposition.setSize(content.size());

                contentType.setParameter("name*", filename);
                disposition.setParameter("filename*", filename);

                // Note: if the account / server supports message references correctly,
                // we could instead create this message part from reference instead
                auto part = QMailMessagePart::fromData(content, disposition, contentType, QMailMessageBody::EightBit);
                messageParts.push_back(part);
                messagePartPointers.push_back(&part);

            } else if (attachment.startsWith("file://")) {
                // Attaching a file from a local URL.
                attachments.append(QUrl(attachment).toLocalFile());
            } else if (attachment.startsWith("message://")) {
                // Attaching a part from a in-memory message.
                const QString content = attachment.mid(10);
                int sep = content.indexOf('/');
                QMailMessageId msgId(content.left(sep).toULongLong());
                QSharedPointer<QMailMessage> message
                    = cachedMemoryMessages->value(msgId);
                if (message) {
                    const QMailMessagePart::Location location(content.mid(sep + 1));
                    if (message->contains(location)) {
                        // Ensure that the part pointer stays alive up to the setAttachments() call.
                        memoryMessages.append(message);
                        const QMailMessagePart *part = &message->partAt(location);
                        messagePartPointers.append(part);
                    }
                }
            } else {
                // Attaching a file from a path.
                attachments.append(attachment);
            }
        }

        msg->setAttachments(messagePartPointers);
        msg->addAttachments(attachments);
    }

    //setting readReceipt here to make sure that used email address is the latest one set for email message
    msg->requestReadReceipt(requestReadReceipt() ? msg->from() : QMailAddress());

    // set message basic attributes
    msg->setDate(QMailTimeStamp::currentDateTime());
    msg->setStatus(QMailMessage::Outgoing, true);
    msg->setStatus(QMailMessage::ContentAvailable, true);
    msg->setStatus(QMailMessage::PartialContentAvailable, true);
    msg->setStatus(QMailMessage::Read, true);
    msg->setStatus((QMailMessage::Outbox | QMailMessage::Draft), true);

    msg->setParentFolderId(QMailFolderId::LocalStorageFolderId);

    msg->setMessageType(QMailMessage::Email);
    msg->setSize(msg->indicativeSize() * 1024);
}

void EmailMessage::emitSignals()
{
    if (m_attachments.size()) {
        emit attachmentsChanged();
    }

    if (contentType() == EmailMessage::HTML)
        emit htmlBodyChanged();

    if (m_newMessage)
        emit messageIdChanged();

    emit folderIdChanged();
    emit storedMessageChanged();
    emit readChanged();
}

void EmailMessage::emitMessageReloadedSignals()
{
    // reset calendar invitation properties
    m_calendarInvitationUrl = QString();
    m_calendarStatus = Unknown;

    if (contentType() == EmailMessage::HTML) {
        emit htmlBodyChanged();
    }

    emit accountIdChanged();
    emit accountAddressChanged();
    emit folderIdChanged();
    emit attachmentsChanged();
    emit calendarInvitationUrlChanged();
    emit hasCalendarInvitationChanged();
    emit hasCalendarCancellationChanged();
    emit calendarInvitationStatusChanged();
    emit calendarInvitationBodyChanged();
    emit calendarInvitationSupportsEmailResponsesChanged();
    emit bccChanged();
    emit ccChanged();
    emit dateChanged();
    emit fromChanged();
    emit bodyChanged();
    emit inReplyToChanged();
    emit messageIdChanged();
    emit multipleRecipientsChanged();
    emit priorityChanged();
    emit readChanged();
    emit recipientsChanged();
    emit recipientsDisplayNameChanged();
    emit replyToChanged();
    emit responseTypeChanged();
    emit requestReadReceiptChanged();
    emit subjectChanged();
    emit storedMessageChanged();
    emit toChanged();
    emit quotedBodyChanged();
    emit canDecryptChanged();
    emit cryptoProtocolChanged();

    // Update and emit cryptography status.
    if (m_autoVerifySignature) {
        verifySignature();
    } else if (m_msg.status() & QMailMessageMetaData::HasSignature) {
        setSignatureStatus(EmailMessage::SignedUnchecked);
    } else {
        setSignatureStatus(EmailMessage::NoDigitalSignature);
    }

    if (m_msg.isEncrypted()) {
        setEncryptionStatus(EmailMessage::Encrypted);
    }
}

void EmailMessage::requestMessageDownload()
{
    connect(EmailAgent::instance(), &EmailAgent::messagesDownloaded,
            this, &EmailMessage::onMessagesDownloaded);

    m_downloadActionId = EmailAgent::instance()->downloadMessages(QMailMessageIdList() << m_id,
                                                                  QMailRetrievalAction::Content);
}

void EmailMessage::requestMessagePartDownload(const QMailMessagePartContainer *container)
{
    connect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
            this, &EmailMessage::onMessagePartDownloaded);

    QMailMessagePart::Location location = static_cast<const QMailMessagePart *>(container)->location();
    m_downloadActionId = EmailAgent::instance()->downloadMessagePart(location);
}

void EmailMessage::requestInlinePartsDownload(const QMap<QString, QMailMessagePartContainer::Location> &inlineParts)
{
    connect(EmailAgent::instance(), &EmailAgent::messagePartDownloaded,
            this, &EmailMessage::onInlinePartDownloaded);

    QMapIterator<QString, QMailMessagePartContainer::Location> iter(inlineParts);
    while (iter.hasNext()) {
        iter.next();
        EmailAgent::instance()->downloadMessagePart(iter.value());
    }
}

QString EmailMessage::imageMimeType(const QMailMessageContentType &contentType, const QString &fileName)
{
    if (contentType.matches("image")) {
        return QString("image/%1").arg(QString::fromLatin1(contentType.subType().toLower()));
    }

    QFileInfo fileInfo(fileName);
    QString fileType = fileInfo.suffix().toLower();
    if (supportedImageTypes.contains(fileType)) {
        return QString("image/%1").arg(fileType);
    } else {
        qCWarning(lcEmail) << "Unsupported content type:"
                           << contentType.type().toLower() + "/" + contentType.subType().toLower()
                           << " from file: " << fileName;
        return QString();
    }
}

void EmailMessage::insertInlineImage(const QMailMessagePart &inlinePart)
{
    if (!inlinePart.contentID().isEmpty()) {
        QString imgFormat = imageMimeType(inlinePart.contentType(), inlinePart.displayName());
        if (!imgFormat.isEmpty()) {
            QString contentId;
            QString loadingPlaceHolder = QString("cid:%1\" nemo-inline-image-loading=\"yes\"").arg(inlinePart.contentID());
            if (m_htmlText.contains(loadingPlaceHolder)) {
                contentId = loadingPlaceHolder;
            } else {
                contentId = QString("cid:%1\"").arg(inlinePart.contentID());
            }
            QString bodyData;
            if (inlinePart.body().transferEncoding() == QMailMessageBody::Base64) {
                bodyData = QString::fromLatin1(inlinePart.body().data(QMailMessageBody::Encoded));
            } else {
                bodyData = QString::fromLatin1(inlinePart.body().data(QMailMessageBody::Decoded).toBase64());
            }
            QString blobImage = QString("data:%1;base64,%2\" nemo-inline-image-loading=\"no\"").arg(imgFormat, bodyData);
            m_htmlText.replace(contentId, blobImage);
        } else {
            // restore original content if we can't determine the inline part type
            removeInlineImagePlaceholder(inlinePart);
        }
    }
}

void EmailMessage::removeInlineImagePlaceholder(const QMailMessagePart &inlinePart)
{
    if (!inlinePart.contentID().isEmpty()) {
        QString loadingPlaceHolder = QString("cid:%1\" nemo-inline-image-loading=\"yes\"").arg(inlinePart.contentID());
        QString inlineContentId = QString("cid:%1\"").arg(inlinePart.contentID());
        m_htmlText.replace(loadingPlaceHolder, inlineContentId);
    }
}

void EmailMessage::insertInlineImages(const QList<QMailMessagePart::Location> &inlineParts)
{
    for (const QMailMessagePart::Location &location : inlineParts) {
        const QMailMessagePart &sourcePart = m_msg.partAt(location);
        if (sourcePart.contentAvailable()) {
            insertInlineImage(sourcePart);
        } else if (!m_partsToDownload.contains(location.toString(true))) {
            QString contentId = QString("cid:%1\"").arg(sourcePart.contentID());
            QString loadingPlaceHolder = contentId + QString::fromLatin1(" nemo-inline-image-loading=\"yes\"");
            m_htmlText.replace(contentId, loadingPlaceHolder);
            m_partsToDownload.insert(location.toString(true), location);
        }
    }
    if (!m_partsToDownload.isEmpty()) {
        requestInlinePartsDownload(m_partsToDownload);
    } else {
        m_htmlBodyConstructed = true;
        emit htmlBodyChanged();
    }
}

const QMailMessagePart* EmailMessage::getCalendarPart() const
{
    const QMailMessagePart *result = 0;
    PartFinder finder("text", "calendar", result);
    m_msg.foreachPart(finder);
    return result;
}

void EmailMessage::saveTempCalendarInvitation(const QMailMessagePart &calendarPart)
{
    QString calendarFileName = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
            + QDir::separator() + calendarPart.identifier();

    QString path = calendarPart.writeBodyTo(calendarFileName);
    if (!path.isEmpty()) {
        m_calendarStatus = Saved;
        m_calendarInvitationUrl = path.prepend("file://");
        emit calendarInvitationStatusChanged();
        emit calendarInvitationUrlChanged();
    } else {
        qCWarning(lcEmail) << "ERROR: Failed to save calendar file to location" << calendarFileName;
        m_calendarStatus = FailedToSave;
        emit calendarInvitationStatusChanged();
    }
}

void EmailMessage::onAttachmentDownloadStatusChanged(const QString &attachmentLocation,
                                                     EmailAgent::AttachmentStatus status)
{
    if (status == EmailAgent::Unknown
        || status == EmailAgent::Queued
        || status == EmailAgent::Downloading
        || status == EmailAgent::NotDownloaded)
        return;

    disconnect(EmailAgent::instance(), &EmailAgent::attachmentDownloadStatusChanged,
               this, &EmailMessage::onAttachmentDownloadStatusChanged);
    if (attachmentLocation == m_signatureLocation) {
        if (status == EmailAgent::Downloaded) {
            verifySignature();
        } else {
            m_signatureLocation.clear();
            setSignatureStatus(EmailMessage::SignatureMissing);
        }
    } else if (attachmentLocation == m_cryptedDataLocation) {
        if (status == EmailAgent::Downloaded) {
            decrypt();
        } else {
            m_cryptedDataLocation.clear();
            setEncryptionStatus(EmailMessage::EncryptedDataMissing);
        }
    }
}

static EmailMessage::SignatureStatus toSignatureStatus(QMailCrypto::SignatureResult result)
{
    switch (result) {
    case QMailCrypto::SignatureValid:
        return EmailMessage::SignedValid;
    case QMailCrypto::SignatureExpired:
    case QMailCrypto::KeyExpired:
    case QMailCrypto::CertificateRevoked:
        return EmailMessage::SignedExpired;
    case QMailCrypto::BadSignature:
        return EmailMessage::SignedInvalid;
    case QMailCrypto::MissingKey:
        return EmailMessage::SignedMissing;
    case QMailCrypto::MissingSignature:
        return EmailMessage::NoDigitalSignature;
    default:
        return EmailMessage::SignedFailure;
    }
}

void EmailMessage::onVerifyCompleted(QMailCrypto::VerificationResult result)
{
    m_cryptoResult = result;

    // Status is unchecked as long as some parts are missing.
    EmailMessage::SignatureStatus signatureStatus = toSignatureStatus(m_cryptoResult.summary);

    if (signatureStatus == m_signatureStatus)
        return;
    setSignatureStatus(signatureStatus);

    if (m_signingPlugin != m_cryptoResult.engine) {
        m_signingPlugin = m_cryptoResult.engine;
        emit signingPluginChanged();
    }

    m_signingKeys.clear();
    for (int i = 0; i < m_cryptoResult.keyResults.length(); i++)
        m_signingKeys.append(m_cryptoResult.keyResults.at(i).key);
    emit signingKeysChanged();
}

EmailMessage::SignatureStatus EmailMessage::getSignatureStatusForKey(const QString &keyIdentifier) const
{
    foreach (const QMailCrypto::KeyResult &result, m_cryptoResult.keyResults) {
        if (result.key == keyIdentifier)
            return toSignatureStatus(result.status);
    }
    return EmailMessage::SignedMissing;
}

static QMailCrypto::VerificationResult verificationHelper(QMailMessage *message, const QString &pluginName)
{
    QMailCryptographicServiceInterface *engine = nullptr;
    const QMailMessagePartContainer *cryptoContainer = nullptr;
    // Use specified account crypto plugin, if any.
    if (pluginName.isEmpty()) {
        cryptoContainer
            = QMailCryptographicService::findSignedContainer(message, &engine);
    } else {
        engine = QMailCryptographicService::instance()->instance(pluginName);
        if (engine)
            cryptoContainer = engine->findSignedContainer(message);
    }
    QMailCrypto::VerificationResult result = (cryptoContainer && engine)
        ? engine->verifySignature(*cryptoContainer)
        : QMailCrypto::VerificationResult(QMailCrypto::MissingSignature);
    delete message;

    return result;
}

void EmailMessage::verifySignature()
{
    if (m_msg.status() & QMailMessageMetaData::HasSignature) {
        const QMailMessagePartContainer *cryptoContainer
            = QMailCryptographicService::findSignedContainer(&m_msg);
        if (cryptoContainer && cryptoContainer->partCount() > 1) {
            const QMailMessagePart &signature = cryptoContainer->partAt(1);
            if (!signature.contentAvailable() && m_signatureLocation.isEmpty()) {
                m_signatureLocation = signature.location().toString(true);
                setSignatureStatus(EmailMessage::SignatureDownloading);

                connect(EmailAgent::instance(), &EmailAgent::attachmentDownloadStatusChanged,
                        this, &EmailMessage::onAttachmentDownloadStatusChanged);
                EmailAgent::instance()->downloadAttachment(m_msg.id().toULongLong(),
                                                           m_signatureLocation);
                return;
            } else if (!signature.contentAvailable()) {
                return;
            }
        }
        setSignatureStatus(EmailMessage::SignatureChecking);

        // Execute verification in a thread, using a copy of the message.
        QFutureWatcher<QMailCrypto::VerificationResult> *verifyingWatcher
          = new QFutureWatcher<QMailCrypto::VerificationResult>(this);
        connect(verifyingWatcher,
                &QFutureWatcher<QMailCrypto::VerificationResult>::finished,
                this,
                [=] {
                    verifyingWatcher->deleteLater();
                    onVerifyCompleted(verifyingWatcher->result());
                });
        // Delegate the ownership to the thread later.
        // Reload the message, if not memory only.
        QMailMessage *verificationCopy
            = m_msg.id().isValid() ? new QMailMessage(m_msg.id()) : new QMailMessage(m_msg);
        QMailAccountConfiguration config(m_msg.parentAccountId());
        const QString pluginName = QMailCryptographicServiceConfiguration(&config).signatureType();
        QFuture<QMailCrypto::VerificationResult> future =
            QtConcurrent::run(verificationHelper, verificationCopy, pluginName);
        verifyingWatcher->setFuture(future);
    } else {
        setSignatureStatus(EmailMessage::NoDigitalSignature);
    }
}

EmailMessage::CryptoProtocol EmailMessage::cryptoProtocolForKey(const QString &pluginName,
                                                                const QString &keyIdentifier) const
{
    Q_UNUSED(keyIdentifier); // Will be used when plugin is multi-protocol,
                             // like a sailfish-secret based QMF plugin.

    // These are QMF plugin names.
    if (pluginName.compare("libgpgme.so") == 0
        || pluginName.compare("librnp.so") == 0) {
        return EmailMessage::OpenPGP;
    } else if (pluginName.compare("libsmime.so") == 0) {
        return EmailMessage::SecureMIME;
    } else {
        return EmailMessage::UnknownProtocol;
    }
}

QStringList EmailMessage::toEmailAddresses() const
{
    QStringList to;
    QList<QMailAddress> addresses = m_msg.to();
    for (const QMailAddress &address : addresses) {
        to << address.address();
    }
    return to;
}

QStringList EmailMessage::ccEmailAddresses() const
{
    QStringList cc;
    QList<QMailAddress> addresses = m_msg.cc();
    for (const QMailAddress &address : addresses) {
        cc << address.address();
    }
    return cc;
}

EmailMessage::CryptoProtocol EmailMessage::cryptoProtocol() const
{
    if (m_msg.multipartType() == QMailMessagePartContainer::MultipartSigned && m_msg.partCount() == 2) {
        const QMailMessagePart &signature = m_msg.partAt(1);
        if (signature.contentType().matches("application", "pgp-signature")) {
            return OpenPGP;
        } else if (signature.contentType().matches("application", "pkcs7-signature")
                   || signature.contentType().matches("application", "x-pkcs7-signature")) {
            return SecureMIME;
        }
    } else if (m_msg.isEncrypted()) {
        const QMailMessagePart &control = m_msg.partAt(0);
        if (control.contentType().matches("application", "pgp-encrypted")) {
            return OpenPGP;
        }
    }
    return UnknownProtocol;
}

bool EmailMessage::canDecrypt() const
{
    if (m_id.isValid()) {
        QMailAccountConfiguration config(m_msg.parentAccountId());
        const QString pluginName = QMailCryptographicServiceConfiguration(&config).signatureType();
        return QMailCryptographicService::canDecrypt(m_msg, pluginName);
    }
    return false;
}

typedef QPair<QSharedPointer<QMailMessage>, QMailCrypto::DecryptionResult> DecryptionMessage;
static DecryptionMessage decryptionHelper(QMailMessage *message, const QString &pluginName)
{
    const QMailCrypto::DecryptionResult result = QMailCryptographicService::decrypt(message, pluginName);
    // Decryption is for memory only, remove any link to the stored version.
    message->setId(QMailMessageId());
    return DecryptionMessage(QSharedPointer<QMailMessage>(message), result);
}

void EmailMessage::decrypt()
{
    if (m_msg.isEncrypted()) {
        const QMailMessagePart &encoded = m_msg.partAt(1);
        if (!encoded.contentAvailable() && m_cryptedDataLocation.isEmpty()) {
            m_cryptedDataLocation = encoded.location().toString(true);
            setEncryptionStatus(EmailMessage::EncryptedDataDownloading);

            connect(EmailAgent::instance(), &EmailAgent::attachmentDownloadStatusChanged,
                    this, &EmailMessage::onAttachmentDownloadStatusChanged);
            EmailAgent::instance()->downloadAttachment(m_msg.id().toULongLong(),
                                                       m_cryptedDataLocation);
            return;
        } else if (!encoded.contentAvailable()) {
            return;
        }
        setEncryptionStatus(EmailMessage::Decrypting);

        // Execute decryption in a thread, using a copy of the message.
        QFutureWatcher<DecryptionMessage> *decryptingWatcher
          = new QFutureWatcher<DecryptionMessage>(this);
        connect(decryptingWatcher,
                &QFutureWatcher<DecryptionMessage>::finished,
                this,
                [=] {
                    decryptingWatcher->deleteLater();
                    DecryptionMessage result = decryptingWatcher->result();
                    if (result.second.status == QMailCrypto::Decrypted) {
                        setEncryptionStatus(EmailMessage::NoDigitalEncryption);
                        m_decryptedMessage = true;
                        cachedMemoryMessages->insert(m_id, result.first);
                        m_msg = *result.first;
                        m_bodyText = EmailAgent::instance()->bodyPlainText(m_msg);
                        emitMessageReloadedSignals();
                    } else {
                        setEncryptionStatus(EmailMessage::DecryptionFailure);
                    }
                });
        // Delegate the ownership to the thread later.
        QMailMessage *decryptionCopy = new QMailMessage(m_msg.id());
        QMailAccountConfiguration config(m_msg.parentAccountId());
        const QString pluginName = QMailCryptographicServiceConfiguration(&config).signatureType();
        QFuture<DecryptionMessage> future =
            QtConcurrent::run(decryptionHelper, decryptionCopy, pluginName);
        decryptingWatcher->setFuture(future);
    } else {
        setEncryptionStatus(EmailMessage::NoDigitalEncryption);
    }
}
